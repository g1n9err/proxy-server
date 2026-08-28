# Proxy Server

A multiplexed HTTP proxy written in C, where clients connect over TCP and the
proxy forwards requests to an origin server over Unix socketpairs.

## Overview

The proxy accepts up to **10 concurrent client connections** on `127.0.0.1:8080`
and relays traffic to a dedicated origin process:

```text
Clients ──TCP──▶ Proxy ──AF_UNIX socketpairs──▶ Origin (origin_pipes)
```

Requests and responses use a simplified HTTP-like protocol (requests such as
`GET /index`, `POST`, `OPTIONS`), with `\n` line framing and bodies sized by
`Content-Length`. The proxy validates requests, enforces body-size limits,
blocks forbidden methods/paths, and serves repeatable `GET`s from a small
on-disk cache (`cache/`).

## Architecture

Everything runs in a **single-threaded `poll()` event loop** — no threads, no
forking per request:

- One `pollfd` array covers the listening socket, all active client sockets,
  and all 10 origin channels, so client reads, client writes, and origin
  replies are multiplexed in a single wait.
- At startup the proxy `fork()`s the origin binary and connects to it over
  `socketpair(AF_UNIX, ...)` descriptors, `dup2()`'d to fixed fds (`100+`) in
  the child before `exec`.
- Each client is tracked by a small state machine
  (`reading request → waiting for origin → writing response`), with one
  origin channel assigned per in-flight request.
- Cacheable responses are written to disk and reused for identical subsequent
  requests, avoiding a round-trip to the origin.

Source layout: `src/proxy_main.c` (event loop), `src/proxy_clients.c`
(client handling), `src/proxy_origin.c` (origin channels), `src/proxy_cache.c`
(cache), `src/http_parse.c` (request parsing).

## How to Build & Run

Requires a C compiler and `make` on Linux.

```bash
make            # builds the origin simulators and the proxy binary
./proxy         # listens on port 8080, spawns the origin, logs to stderr
```

Stop the proxy with `Ctrl+C`. Port, origin binary path, and limits
(`MAX_CLIENTS`, `MAX_BODY_SIZE`, cache size) are compile-time defaults defined
in `src/proxy.h` and `src/proxy_main.c`.

```bash
make clean      # remove binaries and cached responses
```

## Testing

Run the full end-to-end suite (starts the proxy, exercises every scenario,
reports PASS/FAIL per check):

```bash
make test
```

Or drive the proxy manually with the bundled simulator client:

```bash
serv_cl/simulators/test_client 127.0.0.1 8080 scenario all
serv_cl/simulators/test_client 127.0.0.1 8080 get /index
serv_cl/simulators/test_client 127.0.0.1 8080 post /user hello
serv_cl/simulators/test_client 127.0.0.1 8080 forbidden
```

For ad-hoc checks with any TCP client, send requests directly with bare `\n`
framing (e.g. with `netcat`):

```bash
printf 'GET /index HTTP/1.1\nContent-Length: 0\n\n' | nc 127.0.0.1 8080
```

Note that `curl` does **not** work here: it always sends `\r\n` framing,
which the proxy's simplified protocol does not accept.
