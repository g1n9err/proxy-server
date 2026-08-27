#include "proxy.h"
#include "http_parse.h"
#include "proxy_cache.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define RESP_CAP_FIRST   4096
#define RESP_CAP_MAX     (MAX_RESPONSE_SIZE + MAX_HEADER_SIZE + 64)

static void channel_reset(struct channel *h)
{
    free(h->req);
    h->req = NULL;
    h->req_len = 0;
    h->req_off = 0;
    h->resp_len = 0;
    h->discard = 0;
    h->expected_total = 0;
    h->client_idx = -1;
    h->method[0] = '\0';
    h->request_line[0] = '\0';
}

int origin_spawn(const char *origin_bin)
{
    int sv[ORIGIN_CHANNELS][2];

    for (int i = 0; i < ORIGIN_CHANNELS; i++) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv[i]) < 0) {
            perror("socketpair");
            return -1;
        }
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return -1;
    }
    if (pid == 0) {
        close(g_proxy.listen_fd);
        for (int i = 0; i < ORIGIN_CHANNELS; i++) {
            close(sv[i][0]);
            dup2(sv[i][1], ORIGIN_FD_BASE + 2 * i);
            dup2(sv[i][1], ORIGIN_FD_BASE + 2 * i + 1);
        }
        for (int i = 0; i < ORIGIN_CHANNELS; i++) {
            if (sv[i][1] < ORIGIN_FD_BASE ||
                sv[i][1] >= ORIGIN_FD_BASE + 2 * ORIGIN_CHANNELS)
                close(sv[i][1]);
        }
        execl(origin_bin, "origin_pipes", "--base-fd", "100", (char *)NULL);
        fprintf(stderr, "[proxy] exec %s failed: %s\n", origin_bin,
                strerror(errno));
        _exit(127);
    }

    g_proxy.origin_pid = pid;
    for (int i = 0; i < ORIGIN_CHANNELS; i++) {
        close(sv[i][1]);
        struct channel *h = &g_proxy.channels[i];
        memset(h, 0, sizeof(*h));
        h->fd = sv[i][0];
        h->state = CH_FREE;
        channel_reset(h);
    }
    return 0;
}

int channel_acquire(void)
{
    for (int i = 0; i < ORIGIN_CHANNELS; i++) {
        if (g_proxy.channels[i].state == CH_FREE)
            return i;
    }
    return -1;
}

void channel_assign(int ch, int client_idx, const char *data, size_t len,
                    const char *method, const char *request_line)
{
    struct channel *h = &g_proxy.channels[ch];
    channel_reset(h);
    h->req = malloc(len);
    if (!h->req) {
        h->state = CH_DEAD;
        client_origin_failed(client_idx);
        return;
    }
    memcpy(h->req, data, len);
    h->req_len = len;
    h->req_off = 0;
    snprintf(h->method, sizeof(h->method), "%s", method);
    snprintf(h->request_line, sizeof(h->request_line), "%s", request_line);
    h->client_idx = client_idx;
    h->state = CH_ASSIGNED;
}

/* Origin communication failed: release the channel and give the waiting
 * client (if any) a 502. */
static void channel_fail(int ch)
{
    struct channel *h = &g_proxy.channels[ch];
    int client_idx = h->client_idx;

    free(h->req);
    h->req = NULL;
    free(h->resp);
    h->resp = NULL;
    h->resp_len = 0;
    h->resp_cap = 0;

    close(h->fd);
    h->fd = -1;
    h->state = CH_DEAD;
    channel_reset(h);

    if (client_idx >= 0) {
        struct client *c = &g_proxy.clients[client_idx];
        if (c->active && c->state == CLIENT_WAITING_FOR_ORIGIN) {
            c->channel = -1;
            client_origin_failed(client_idx);
        }
    }
    logf_("origin channel %d failed", ch);
}

static int channel_is_head(const struct channel *h)
{
    return strcmp(h->method, "HEAD") == 0;
}

static void channel_response_complete(int ch)
{
    struct channel *h = &g_proxy.channels[ch];
    size_t total = h->expected_total;
    int client_idx = h->client_idx;

    h->state = CH_FREE;
    h->client_idx = -1;

    if (client_idx < 0) {
        /* client disconnected while the origin was working: discard */
        h->resp_len = 0;
        logf_("origin channel %d: response discarded (client gone)", ch);
        return;
    }

    struct client *c = &g_proxy.clients[client_idx];
    if (!c->active || c->state != CLIENT_WAITING_FOR_ORIGIN) {
        h->resp_len = 0;
        return;
    }

    int cacheable = (strcmp(h->method, "GET") == 0 || channel_is_head(h)) &&
                    http_response_status(h->resp, h->resp_len) == 200;
    if (cacheable)
        cache_store(h->request_line, h->resp, total);

    c->channel = -1;
    client_deliver_response(client_idx, h->resp, total);
    h->resp_len = 0;
}

static void channel_on_writable(int ch)
{
    struct channel *h = &g_proxy.channels[ch];

    while (h->req_off < h->req_len) {
        ssize_t n = send(h->fd, h->req + h->req_off, h->req_len - h->req_off, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            channel_fail(ch);
            return;
        }
        h->req_off += (size_t)n;
    }

    free(h->req);
    h->req = NULL;
    h->state = CH_WAITING;
}

static void channel_on_readable(int ch)
{
    struct channel *h = &g_proxy.channels[ch];
    int is_head = channel_is_head(h);

    if (h->state == CH_ASSIGNED) {
        /* origin must not talk before the full request was sent */
        channel_fail(ch);
        return;
    }

    if (h->discard) {
        char scratch[8192];
        size_t want = h->expected_total - h->resp_len;
        if (want > sizeof(scratch))
            want = sizeof(scratch);
        ssize_t n = recv(h->fd, scratch, want, 0);
        if (n == 0) {
            channel_fail(ch);
            return;
        }
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            channel_fail(ch);
            return;
        }
        h->resp_len += (size_t)n;
        if (h->resp_len >= h->expected_total) {
            logf_("origin channel %d: response exceeds MAX_RESPONSE_SIZE, "
                  "discarded", ch);
            h->resp_len = 0;
            h->discard = 0;
            if (h->client_idx >= 0) {
                struct client *c = &g_proxy.clients[h->client_idx];
                if (c->active && c->state == CLIENT_WAITING_FOR_ORIGIN) {
                    c->channel = -1;
                    client_origin_failed(h->client_idx);
                }
            }
            h->state = CH_FREE;
            h->client_idx = -1;
            h->resp_len = 0;
        }
        return;
    }

    if (h->resp_cap - h->resp_len == 0) {
        size_t ncap = h->resp_cap ? h->resp_cap * 2 : RESP_CAP_FIRST;
        if (ncap > RESP_CAP_MAX)
            ncap = RESP_CAP_MAX;
        if (ncap == h->resp_cap) {
            /* buffer at its cap but the response is not framed yet */
            channel_fail(ch);
            return;
        }
        char *nbuf = realloc(h->resp, ncap);
        if (!nbuf) {
            channel_fail(ch);
            return;
        }
        h->resp = nbuf;
        h->resp_cap = ncap;
    }

    ssize_t n = recv(h->fd, h->resp + h->resp_len, h->resp_cap - h->resp_len, 0);
    if (n == 0) {
        channel_fail(ch);
        return;
    }
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        channel_fail(ch);
        return;
    }
    h->resp_len += (size_t)n;

    size_t total = 0;
    enum http_frame_result fr = http_frame_response(h->resp, h->resp_len,
                                                    is_head, &total);
    switch (fr) {
    case HTTP_NEED_MORE:
        return;
    case HTTP_BAD:
        channel_fail(ch);
        return;
    case HTTP_TOO_BIG:
        h->discard = 1;
        h->expected_total = total;
        return;
    case HTTP_COMPLETE:
        h->expected_total = total;
        channel_response_complete(ch);
        return;
    }
}

void channel_on_revents(int ch, short revents)
{
    struct channel *h = &g_proxy.channels[ch];

    if (h->state == CH_FREE || h->state == CH_DEAD)
        return;
    if (revents & POLLNVAL) {
        channel_fail(ch);
        return;
    }
    if (revents & POLLOUT)
        channel_on_writable(ch);
    if (h->state == CH_FREE || h->state == CH_DEAD)
        return;
    if (revents & (POLLIN | POLLHUP | POLLERR))
        channel_on_readable(ch);
}

void channel_release_client(int ch)
{
    struct channel *h = &g_proxy.channels[ch];
    if (h->state == CH_ASSIGNED || h->state == CH_WAITING) {
        /* finish the exchange, then discard the response when it arrives */
        h->client_idx = -1;
    }
}

void channels_shutdown(void)
{
    for (int i = 0; i < ORIGIN_CHANNELS; i++) {
        struct channel *h = &g_proxy.channels[i];
        if (h->fd >= 0) {
            close(h->fd);
            h->fd = -1;
        }
        free(h->req);
        free(h->resp);
        h->req = NULL;
        h->resp = NULL;
        h->state = CH_DEAD;
    }
}
