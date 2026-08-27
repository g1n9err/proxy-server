#include "proxy.h"
#include "http_parse.h"
#include "proxy_cache.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Request filtering: statically defined blocked words, matched
 * case-insensitively against POST bodies only. */
static const char *blocked_keywords[] = {
    "forbidden",
    "blocked",
    "restricted",
};

void clients_init(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &g_proxy.clients[i];
        memset(c, 0, sizeof(*c));
        c->fd = -1;
        c->channel = -1;
        c->state = CLIENT_READING_REQUEST;
    }
}

static void consume_request(struct client *c, size_t total)
{
    size_t remain = c->in_len - total;
    if (remain)
        memmove(c->in, c->in + total, remain);
    c->in_len = remain;
}

static int post_body_blocked(const char *body, size_t len)
{
    for (size_t i = 0; i < sizeof(blocked_keywords) / sizeof(blocked_keywords[0]); i++) {
        if (str_casestr(body, len, blocked_keywords[i]))
            return 1;
    }
    return 0;
}

/* Queue an error response. close_conn decides the Connection header and
 * whether the socket is closed after the response is flushed. */
static void client_send_error(int idx, int code, const char *reason,
                              const char *body, int close_conn)
{
    struct client *c = &g_proxy.clients[idx];
    size_t blen = body ? strlen(body) : 0;
    char *buf = malloc(blen + 128);
    if (!buf) {
        client_close(idx);
        return;
    }
    int n = snprintf(buf, blen + 128,
                     "HTTP/1.1 %d %s\n"
                     "Content-Length: %zu\n"
                     "Connection: %s\n"
                     "\n"
                     "%s",
                     code, reason, blen, close_conn ? "close" : "keep-alive",
                     body ? body : "");
    free(c->out);
    c->out = buf;
    c->out_len = (size_t)n;
    c->out_off = 0;
    c->close_after_send = close_conn;
    c->state = CLIENT_SENDING_RESPONSE;
    logf_("client %d: %d %s", idx, code, reason);
}

/* Reject a request. exact=1: drain_left more request bytes are still
 * expected from the client; exact=0: framing unknown, drain until EOF. */
static void client_reject(int idx, int code, const char *reason,
                          size_t drain_left, int exact)
{
    client_send_error(idx, code, reason, NULL, 1);
    struct client *c = &g_proxy.clients[idx];
    if (exact) {
        c->drain_left = drain_left;
        c->drain_until_eof = 0;
    } else {
        c->drain_left = 0;
        c->drain_until_eof = 1;
    }
    c->drained = 0;
}

int client_deliver_response(int idx, const char *raw, size_t raw_len)
{
    struct client *c = &g_proxy.clients[idx];
    char *out = NULL;
    size_t out_len = 0;

    if (http_compose_for_client(raw, raw_len, c->connection_close, &out, &out_len) < 0) {
        client_send_error(idx, 500, "Internal Server Error", NULL, 1);
        return -1;
    }
    free(c->out);
    c->out = out;
    c->out_len = out_len;
    c->out_off = 0;
    c->close_after_send = c->connection_close;
    c->state = CLIENT_SENDING_RESPONSE;
    return 0;
}

void client_origin_failed(int idx)
{
    struct client *c = &g_proxy.clients[idx];
    if (!c->active || c->state != CLIENT_WAITING_FOR_ORIGIN)
        return;
    client_send_error(idx, 502, "Bad Gateway",
                      "Origin server is temporarily unavailable.",
                      c->connection_close);
}

void client_close(int idx)
{
    struct client *c = &g_proxy.clients[idx];
    if (!c->active)
        return;
    if (c->channel >= 0) {
        channel_release_client(c->channel);
        c->channel = -1;
    }
    close(c->fd);
    free(c->out);
    memset(c, 0, sizeof(*c));
    c->active = 0;
    c->fd = -1;
    c->channel = -1;
    c->state = CLIENT_READING_REQUEST;
    logf_("client slot %d released", idx);
}

void client_accept(void)
{
    int cfd = accept(g_proxy.listen_fd, NULL, NULL);
    if (cfd < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        perror("accept");
        return;
    }

    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!g_proxy.clients[i].active) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        const char *body = "Proxy is temporarily unable to accept new clients.\n";
        char resp[192];
        int n = snprintf(resp, sizeof(resp),
                         "HTTP/1.1 503 Service Unavailable\n"
                         "Content-Length: %zu\n"
                         "Connection: close\n"
                         "\n"
                         "%s",
                         strlen(body), body);
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t s = send(cfd, resp + off, (size_t)n - off, 0);
            if (s < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            off += (size_t)s;
        }
        close(cfd);
        logf_("over capacity: new client rejected with 503");
        return;
    }

    struct client *c = &g_proxy.clients[slot];
    memset(c, 0, sizeof(*c));
    c->active = 1;
    c->fd = cfd;
    c->channel = -1;
    c->state = CLIENT_READING_REQUEST;
    logf_("client accepted: slot %d fd %d", slot, cfd);
}

static void client_try_parse(int idx)
{
    struct client *c = &g_proxy.clients[idx];

    while (c->active && c->state == CLIENT_READING_REQUEST && c->in_len > 0) {
        long he = http_find_header_end(c->in, c->in_len);

        if (he < 0) {
            if (c->in_len > MAX_HEADER_SIZE) {
                client_reject(idx, 413, "Content Too Large", 0, 0);
                return;
            }
            if (c->in_len >= CLIENT_BUF_SIZE - 1) {
                client_reject(idx, 400, "Bad Request", 0, 0);
                return;
            }
            return; /* header section incomplete */
        }

        size_t split = (size_t)he + 2;
        if (split > MAX_HEADER_SIZE) {
            client_reject(idx, 413, "Content Too Large", 0, 0);
            return;
        }

        if (http_parse_request_line(c->in, c->in_len, c->method, c->request_line) < 0) {
            client_reject(idx, 400, "Bad Request", 0, 0);
            return;
        }

        char v[64];
        long cl = 0;
        int have_cl = http_get_header(c->in, split, "Content-Length", v, sizeof(v));
        if (have_cl) {
            cl = http_parse_cl_value(v);
            if (cl < 0) {
                client_reject(idx, 400, "Bad Request", 0, 0);
                return;
            }
        } else if (strcmp(c->method, "POST") == 0) {
            /* a POST must carry a valid Content-Length header */
            client_reject(idx, 400, "Bad Request", 0, 0);
            return;
        }

        if (cl > MAX_BODY_SIZE) {
            size_t buffered_body = c->in_len > split ? c->in_len - split : 0;
            size_t seen = buffered_body < (size_t)cl ? buffered_body : (size_t)cl;
            client_reject(idx, 413, "Content Too Large", (size_t)cl - seen, 1);
            return;
        }

        size_t total = split + (size_t)cl;
        if (c->in_len < total)
            return; /* body incomplete */

        c->content_length = (int)cl;
        c->connection_close = 0;
        if (http_get_header(c->in, split, "Connection", v, sizeof(v)))
            c->connection_close = http_conn_value_is_close(v);

        logf_("request: %s", c->request_line);

        if (strcmp(c->method, "POST") == 0 &&
            post_body_blocked(c->in + split, (size_t)cl)) {
            consume_request(c, total);
            client_send_error(idx, 403, "Forbidden", NULL, 1);
            return;
        }

        if (strcmp(c->method, "GET") == 0 || strcmp(c->method, "HEAD") == 0) {
            int e = cache_lookup(c->request_line);
            if (e >= 0) {
                char *data = NULL;
                size_t dlen = 0;
                if (cache_load(e, &data, &dlen) == 0) {
                    logf_("cache HIT: %s", c->request_line);
                    consume_request(c, total);
                    client_deliver_response(idx, data, dlen);
                    free(data);
                    return;
                }
                logf_("cache HIT but file unreadable: %s", c->request_line);
            } else {
                logf_("cache MISS: %s", c->request_line);
            }
        }

        int ch = channel_acquire();
        if (ch < 0) {
            consume_request(c, total);
            client_send_error(idx, 502, "Bad Gateway",
                              "Origin server is temporarily unavailable.",
                              c->connection_close);
            return;
        }

        channel_assign(ch, idx, c->in, total, c->method, c->request_line);
        consume_request(c, total);
        c->channel = ch;
        c->state = CLIENT_WAITING_FOR_ORIGIN;
    }
}

static void client_on_readable(int idx)
{
    struct client *c = &g_proxy.clients[idx];

    if (c->state == CLIENT_DRAINING_CLOSE) {
        char scratch[4096];
        size_t want = sizeof(scratch);
        if (!c->drain_until_eof && c->drain_left < want)
            want = c->drain_left;
        ssize_t n = recv(c->fd, scratch, want, 0);
        if (n == 0) {
            client_close(idx);
            return;
        }
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            client_close(idx);
            return;
        }
        c->drained += (size_t)n;
        if (!c->drain_until_eof) {
            c->drain_left -= (size_t)n;
            if (c->drain_left == 0) {
                client_close(idx);
                return;
            }
        }
        if (c->drained >= CLIENT_DRAIN_CAP)
            client_close(idx);
        return;
    }

    if (c->state == CLIENT_WAITING_FOR_ORIGIN) {
        /* unexpected early bytes: keep them for the next request round;
         * EOF means the client left while the origin was still working */
        ssize_t n = recv(c->fd, c->in + c->in_len, CLIENT_BUF_SIZE - 1 - c->in_len, 0);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                return;
            if (n < 0)
                logf_("client %d: recv error while waiting for origin: %s",
                      idx, strerror(errno));
            client_close(idx);
            return;
        }
        c->in_len += (size_t)n;
        if (c->in_len >= CLIENT_BUF_SIZE - 1)
            client_close(idx);
        return;
    }

    if (c->state != CLIENT_READING_REQUEST)
        return;

    ssize_t n = recv(c->fd, c->in + c->in_len, CLIENT_BUF_SIZE - 1 - c->in_len, 0);
    if (n == 0) {
        logf_("client %d disconnected", idx);
        client_close(idx);
        return;
    }
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        client_close(idx);
        return;
    }
    c->in_len += (size_t)n;
    client_try_parse(idx);
}

static void client_on_writable(int idx)
{
    struct client *c = &g_proxy.clients[idx];

    if (c->state != CLIENT_SENDING_RESPONSE || !c->out)
        return;

    while (c->out_off < c->out_len) {
        ssize_t n = send(c->fd, c->out + c->out_off, c->out_len - c->out_off, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            client_close(idx);
            return;
        }
        c->out_off += (size_t)n;
    }

    free(c->out);
    c->out = NULL;
    c->out_len = 0;
    c->out_off = 0;

    if (c->close_after_send) {
        if (c->drain_until_eof || c->drain_left > 0) {
            if (c->drain_until_eof)
                shutdown(c->fd, SHUT_WR);
            c->state = CLIENT_DRAINING_CLOSE;
        } else {
            client_close(idx);
        }
        return;
    }

    /* persistent connection */
    c->state = CLIENT_READING_REQUEST;
    c->method[0] = '\0';
    c->request_line[0] = '\0';
    c->content_length = 0;
    c->connection_close = 0;
    if (c->in_len > 0)
        client_try_parse(idx);
}

void client_on_revents(int idx, short revents)
{
    struct client *c = &g_proxy.clients[idx];
    if (!c->active)
        return;
    if (revents & POLLNVAL) {
        client_close(idx);
        return;
    }
    if (revents & (POLLIN | POLLHUP | POLLERR))
        client_on_readable(idx);
    if (!c->active)
        return;
    if (revents & POLLOUT)
        client_on_writable(idx);
}
