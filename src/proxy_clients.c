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
    for (int client_index = 0; client_index < MAX_CLIENTS; client_index++) {
        struct client *client = &g_proxy.clients[client_index];
        memset(client, 0, sizeof(*client));
        client->fd = -1;
        client->channel = -1;
        client->state = CLIENT_READING_REQUEST;
    }
}

static void consume_request(struct client *client, size_t total)
{
    size_t remain = client->in_len - total;
    if (remain)
        memmove(client->in, client->in + total, remain);
    client->in_len = remain;
}

static int post_body_blocked(const char *body, size_t length)
{
    for (size_t keyword_index = 0;
         keyword_index < sizeof(blocked_keywords) / sizeof(blocked_keywords[0]);
         keyword_index++) {
        if (str_casestr(body, length, blocked_keywords[keyword_index]))
            return 1;
    }
    return 0;
}

/* Queue an error response. close_connection decides the Connection header
 * and whether the socket is closed after the response is flushed. */
static void client_send_error(int client_index, int code, const char *reason,
                              const char *body, int close_connection)
{
    struct client *client = &g_proxy.clients[client_index];
    size_t body_length = body ? strlen(body) : 0;
    char *buffer = malloc(body_length + 128);
    if (!buffer) {
        client_close(client_index);
        return;
    }
    int formatted = snprintf(buffer, body_length + 128,
                             "HTTP/1.1 %d %s\n"
                             "Content-Length: %zu\n"
                             "Connection: %s\n"
                             "\n"
                             "%s",
                             code, reason, body_length,
                             close_connection ? "close" : "keep-alive",
                             body ? body : "");
    free(client->out);
    client->out = buffer;
    client->out_len = (size_t)formatted;
    client->out_off = 0;
    client->close_after_send = close_connection;
    client->state = CLIENT_SENDING_RESPONSE;
    logf_("client %d: %d %s", client_index, code, reason);
}

/* Reject a request. exact=1: drain_left more request bytes are still
 * expected from the client; exact=0: framing unknown, drain until EOF. */
static void client_reject(int client_index, int code, const char *reason,
                          size_t drain_left, int exact)
{
    client_send_error(client_index, code, reason, NULL, 1);
    struct client *client = &g_proxy.clients[client_index];
    if (exact) {
        client->drain_left = drain_left;
        client->drain_until_eof = 0;
    } else {
        client->drain_left = 0;
        client->drain_until_eof = 1;
    }
    client->drained = 0;
}

int client_deliver_response(int client_index, const char *raw,
                            size_t raw_length)
{
    struct client *client = &g_proxy.clients[client_index];
    char *response = NULL;
    size_t response_length = 0;

    if (http_compose_for_client(raw, raw_length, client->connection_close,
                                &response, &response_length) < 0) {
        client_send_error(client_index, 500, "Internal Server Error", NULL, 1);
        return -1;
    }
    free(client->out);
    client->out = response;
    client->out_len = response_length;
    client->out_off = 0;
    client->close_after_send = client->connection_close;
    client->state = CLIENT_SENDING_RESPONSE;
    return 0;
}

void client_origin_failed(int client_index)
{
    struct client *client = &g_proxy.clients[client_index];
    if (!client->active || client->state != CLIENT_WAITING_FOR_ORIGIN)
        return;
    client_send_error(client_index, 502, "Bad Gateway",
                      "Origin server is temporarily unavailable.",
                      client->connection_close);
}

void client_close(int client_index)
{
    struct client *client = &g_proxy.clients[client_index];
    if (!client->active)
        return;
    if (client->channel >= 0) {
        channel_release_client(client->channel);
        client->channel = -1;
    }
    close(client->fd);
    free(client->out);
    memset(client, 0, sizeof(*client));
    client->active = 0;
    client->fd = -1;
    client->channel = -1;
    client->state = CLIENT_READING_REQUEST;
    logf_("client slot %d released", client_index);
}

void client_accept(void)
{
    int client_fd = accept(g_proxy.listen_fd, NULL, NULL);
    if (client_fd < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        perror("accept");
        return;
    }

    int slot = -1;
    for (int client_index = 0; client_index < MAX_CLIENTS; client_index++) {
        if (!g_proxy.clients[client_index].active) {
            slot = client_index;
            break;
        }
    }

    if (slot < 0) {
        const char *body = "Proxy is temporarily unable to accept new clients.\n";
        char response[192];
        int formatted = snprintf(response, sizeof(response),
                                 "HTTP/1.1 503 Service Unavailable\n"
                                 "Content-Length: %zu\n"
                                 "Connection: close\n"
                                 "\n"
                                 "%s",
                                 strlen(body), body);
        size_t offset = 0;
        while (offset < (size_t)formatted) {
            ssize_t sent = send(client_fd, response + offset,
                                (size_t)formatted - offset, SEND_FLAGS);
            if (sent < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            offset += (size_t)sent;
        }
        close(client_fd);
        logf_("over capacity: new client rejected with 503");
        return;
    }

    struct client *client = &g_proxy.clients[slot];
    memset(client, 0, sizeof(*client));
    client->active = 1;
    client->fd = client_fd;
    client->channel = -1;
    client->state = CLIENT_READING_REQUEST;
    logf_("client accepted: slot %d fd %d", slot, client_fd);
}

static void client_try_parse(int client_index)
{
    struct client *client = &g_proxy.clients[client_index];

    while (client->active && client->state == CLIENT_READING_REQUEST &&
           client->in_len > 0) {
        long header_end = http_find_header_end(client->in, client->in_len);

        if (header_end < 0) {
            if (client->in_len > MAX_HEADER_SIZE) {
                client_reject(client_index, 413, "Content Too Large", 0, 0);
                return;
            }
            if (client->in_len >= CLIENT_BUF_SIZE - 1) {
                client_reject(client_index, 400, "Bad Request", 0, 0);
                return;
            }
            return; /* header section incomplete */
        }

        size_t split = (size_t)header_end + 2;
        if (split > MAX_HEADER_SIZE) {
            client_reject(client_index, 413, "Content Too Large", 0, 0);
            return;
        }

        if (http_parse_request_line(client->in, client->in_len,
                                    client->method,
                                    client->request_line) < 0) {
            client_reject(client_index, 400, "Bad Request", 0, 0);
            return;
        }

        char value[64];
        long content_length = 0;
        int have_content_length =
            http_get_header(client->in, split, "Content-Length",
                            value, sizeof(value));
        if (have_content_length) {
            content_length = http_parse_cl_value(value);
            if (content_length < 0) {
                client_reject(client_index, 400, "Bad Request", 0, 0);
                return;
            }
        } else if (strcmp(client->method, "POST") == 0) {
            /* a POST must carry a valid Content-Length header */
            client_reject(client_index, 400, "Bad Request", 0, 0);
            return;
        }

        if (content_length > MAX_BODY_SIZE) {
            size_t buffered_body =
                client->in_len > split ? client->in_len - split : 0;
            size_t seen = buffered_body < (size_t)content_length
                              ? buffered_body
                              : (size_t)content_length;
            client_reject(client_index, 413, "Content Too Large",
                          (size_t)content_length - seen, 1);
            return;
        }

        size_t total = split + (size_t)content_length;
        if (client->in_len < total)
            return; /* body incomplete */

        client->content_length = (int)content_length;
        client->connection_close = 0;
        if (http_get_header(client->in, split, "Connection", value, sizeof(value)))
            client->connection_close = http_conn_value_is_close(value);

        logf_("request: %s", client->request_line);

        if (strcmp(client->method, "POST") == 0 &&
            post_body_blocked(client->in + split, (size_t)content_length)) {
            consume_request(client, total);
            client_send_error(client_index, 403, "Forbidden", NULL, 1);
            return;
        }

        if (strcmp(client->method, "GET") == 0 ||
            strcmp(client->method, "HEAD") == 0) {
            int entry_index = cache_lookup(client->request_line);
            if (entry_index >= 0) {
                char *data = NULL;
                size_t data_length = 0;
                if (cache_load(entry_index, &data, &data_length) == 0) {
                    logf_("cache HIT: %s", client->request_line);
                    consume_request(client, total);
                    client_deliver_response(client_index, data, data_length);
                    free(data);
                    return;
                }
                logf_("cache HIT but file unreadable: %s", client->request_line);
            } else {
                logf_("cache MISS: %s", client->request_line);
            }
        }

        int channel_index = channel_acquire();
        if (channel_index < 0) {
            consume_request(client, total);
            client_send_error(client_index, 502, "Bad Gateway",
                              "Origin server is temporarily unavailable.",
                              client->connection_close);
            return;
        }

        if (channel_assign(channel_index, client_index, client->in, total,
                           client->method, client->request_line) < 0) {
            consume_request(client, total);
            client_send_error(client_index, 502, "Bad Gateway",
                              "Origin server is temporarily unavailable.",
                              client->connection_close);
            return;
        }
        consume_request(client, total);
        client->channel = channel_index;
        client->state = CLIENT_WAITING_FOR_ORIGIN;
    }
}

static void client_on_readable(int client_index)
{
    struct client *client = &g_proxy.clients[client_index];

    if (client->state == CLIENT_DRAINING_CLOSE) {
        char scratch[4096];
        size_t want = sizeof(scratch);
        if (!client->drain_until_eof && client->drain_left < want)
            want = client->drain_left;
        ssize_t received = recv(client->fd, scratch, want, 0);
        if (received == 0) {
            client_close(client_index);
            return;
        }
        if (received < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            client_close(client_index);
            return;
        }
        client->drained += (size_t)received;
        if (!client->drain_until_eof) {
            client->drain_left -= (size_t)received;
            if (client->drain_left == 0) {
                client_close(client_index);
                return;
            }
        }
        if (client->drained >= CLIENT_DRAIN_CAP)
            client_close(client_index);
        return;
    }

    if (client->state == CLIENT_WAITING_FOR_ORIGIN) {
        /* unexpected early bytes: keep them for the next request round;
         * EOF means the client left while the origin was still working */
        ssize_t received = recv(client->fd, client->in + client->in_len,
                                CLIENT_BUF_SIZE - 1 - client->in_len, 0);
        if (received <= 0) {
            if (received < 0 &&
                (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                return;
            if (received < 0)
                logf_("client %d: recv error while waiting for origin: %s",
                      client_index, strerror(errno));
            client_close(client_index);
            return;
        }
        client->in_len += (size_t)received;
        if (client->in_len >= CLIENT_BUF_SIZE - 1)
            client_close(client_index);
        return;
    }

    if (client->state != CLIENT_READING_REQUEST)
        return;

    ssize_t received = recv(client->fd, client->in + client->in_len,
                            CLIENT_BUF_SIZE - 1 - client->in_len, 0);
    if (received == 0) {
        logf_("client %d disconnected", client_index);
        client_close(client_index);
        return;
    }
    if (received < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        client_close(client_index);
        return;
    }
    client->in_len += (size_t)received;
    client_try_parse(client_index);
}

static void client_on_writable(int client_index)
{
    struct client *client = &g_proxy.clients[client_index];

    if (client->state != CLIENT_SENDING_RESPONSE || !client->out)
        return;

    while (client->out_off < client->out_len) {
        ssize_t sent = send(client->fd, client->out + client->out_off,
                            client->out_len - client->out_off, SEND_FLAGS);
        if (sent < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            client_close(client_index);
            return;
        }
        client->out_off += (size_t)sent;
    }

    free(client->out);
    client->out = NULL;
    client->out_len = 0;
    client->out_off = 0;

    if (client->close_after_send) {
        if (client->drain_until_eof || client->drain_left > 0) {
            if (client->drain_until_eof)
                shutdown(client->fd, SHUT_WR);
            client->state = CLIENT_DRAINING_CLOSE;
        } else {
            client_close(client_index);
        }
        return;
    }

    /* persistent connection */
    client->state = CLIENT_READING_REQUEST;
    client->method[0] = '\0';
    client->request_line[0] = '\0';
    client->content_length = 0;
    client->connection_close = 0;
    if (client->in_len > 0)
        client_try_parse(client_index);
}

void client_on_revents(int client_index, short revents)
{
    struct client *client = &g_proxy.clients[client_index];
    if (!client->active)
        return;
    if (revents & POLLNVAL) {
        client_close(client_index);
        return;
    }
    if (revents & (POLLIN | POLLHUP | POLLERR))
        client_on_readable(client_index);
    if (!client->active)
        return;
    if (revents & POLLOUT)
        client_on_writable(client_index);
}
