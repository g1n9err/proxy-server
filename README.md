# proxy-server

A single-threaded HTTP proxy in C. It sits between clients and an origin
server, multiplexes every connection through one `poll()` loop, filters
POST bodies, and caches GET/HEAD responses on disk. No threads, no
external dependencies — just libc and the socket API.

## Features

- Single-process `poll()` event loop, non-blocking sends
- Up to 10 concurrent clients over IPv4 TCP (an 11th gets a clean 503)
- Persistent connections with `Connection: close` support
- Request validation: header/body size limits, malformed request lines
- POST body filtering against a static keyword list (403 on match)
- File-based response cache with FIFO eviction
- Origin reached over pre-connected `socketpair()` channels
- Partial `recv()`/`send()` handling with per-client progress tracking
- Graceful Ctrl+C shutdown — no orphaned children, no leftover cache files

## Protocol

The wire format is simplified HTTP: LF line endings, a `\n\n` header/body
separator, and `Content-Length` framing for bodies. GET, HEAD, POST and
OPTIONS are fully supported; anything else well-formed is forwarded and
the origin decides. Responses rely on `Content-Length` too — no chunked
encoding. The proxy rewrites the `Connection` header on origin responses
to match what the client asked for, so keep-alive stays honest end to end.

## Architecture

```text
clients (TCP/IPv4) ──▶ proxy ──▶ socketpair() pool ──▶ origin process
```

### Event loop

Everything runs in one loop (`src/proxy_main.c`): the listening socket,
all client sockets, and all origin channels are watched by a single
`poll()` call, so one slow client or a slow origin never stalls the
others. Sends use `MSG_DONTWAIT` where available, and partial writes
resume when the descriptor reports writable again.

Signals are handled the boring way: `SIGINT`/`SIGTERM` flip a
`volatile sig_atomic_t` flag, the loop notices, and all cleanup happens
in the main flow. `SIGPIPE` is ignored; writes detect dead peers via
`EPIPE`. A `waitpid(-1, ..., WNOHANG)` sweep each iteration reaps the
origin process if it ever dies mid-run, so no zombies accumulate.

### Client lifecycle

Each client slot walks a small state machine:

```text
READING_REQUEST → WAITING_FOR_ORIGIN → SENDING_RESPONSE → (repeat)
```

Requests are accumulated until the header block parses, then until the
body matches `Content-Length`. Extra bytes that arrive early are buffered
and used for the next request round, so sequential requests on one
connection just work.

### Origin channels

The proxy forks and execs the origin once at startup (`origin_pipes` by
default), connected through 10 pre-established `AF_UNIX` socketpairs
(`src/proxy_origin.c`). In the child each pair is `dup2()`'d to a fixed
fd (`100 + 2*i`), so the origin can serve every channel from a single
`poll()` loop of its own. Channels live in a pool:

- `CH_FREE` — available for assignment
- `CH_ASSIGNED` — request being written to the origin
- `CH_WAITING` — response being read back
- `CH_DEAD` — peer failed; clients waiting on it get a 502

A channel returns to the pool once its response is delivered and can be
reused by another client immediately. If a client disconnects while the
origin is still working, the exchange finishes anyway and the response is
discarded — the channel survives.

### Cache

Responses are stored as raw files under `cache/cache_XXXX.dat`
(`src/proxy_cache.c`) and sent back verbatim on a hit. The cache key is
the full request line, so `GET /foo` and `HEAD /foo` are separate
entries. Only complete `200` responses to GET/HEAD are cached; the table
holds 10 entries and evicts oldest-first (FIFO) by insertion counter,
deleting the evicted file. The directory is wiped on startup and
shutdown.

## Limits and errors

| Limit | Value |
|---|---|
| Concurrent clients | 10 (11th → 503) |
| Request header block | 4096 bytes → 413 |
| Request body | 8192 bytes → 413 |
| Response size | 1 MiB (larger responses drained and discarded) |
| Cache entries | 10, FIFO |

Proxy-generated errors: `400` malformed request, `403` blocked keyword in
a POST body, `413` oversized request, `502` origin unreachable, `503`
client slots exhausted. Keyword matching is case-insensitive and applies
to POST bodies only; the list lives at the top of `src/proxy_clients.c`.

## Layout

```text
src/proxy_main.c     poll() loop, listener, signals, shutdown
src/proxy_clients.c  client state machine, dispatch, POST filtering
src/proxy_origin.c   origin spawn + channel pool
src/proxy_cache.c    file cache, FIFO replacement
src/http_parse.c     request/response parsing and framing helpers
serv_cl/simulators   bundled test client and origin servers
```

## Build and run

Requires a C compiler and `make` (Linux or macOS).

```bash
make                # builds ./proxy and the simulators
./proxy             # listens on 0.0.0.0:8080, spawns the origin
```

Run it from the repository root — the origin binary path is relative.
Logs go to stderr, one line per event. `Ctrl+C` stops it cleanly:
sockets closed, origin terminated and reaped, cache files removed.

Quick manual check with the bundled client:

```bash
serv_cl/simulators/test_client 127.0.0.1 8080 get /index
```

or any raw TCP client with `\n` framing:

```bash
printf 'GET /index HTTP/1.1\nContent-Length: 0\n\n' | nc 127.0.0.1 8080
```

(`curl` won't work — it insists on `\r\n` framing, which this protocol
doesn't speak.)

## Testing

```bash
make test           # end-to-end: request scenarios, 11th-client 503,
                    # oversized 413s, 10 concurrent clients, origin
                    # failure → 502, graceful shutdown, no leftovers
make test-cache     # cache hit + FIFO eviction
make stop           # kill a stray proxy or origin
make clean          # remove binaries, logs and cache
```

Both test targets are self-contained Makefile recipes — they build, boot
the proxy, drive it with the bundled test client, and fail loudly if any
check doesn't hold.
