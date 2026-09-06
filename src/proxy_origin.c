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

static void channel_reset(struct channel *channel)
{
    free(channel->req);
    channel->req = NULL;
    channel->req_len = 0;
    channel->req_off = 0;
    channel->resp_len = 0;
    channel->discard = 0;
    channel->expected_total = 0;
    channel->client_idx = -1;
    channel->method[0] = '\0';
    channel->request_line[0] = '\0';
}

int origin_spawn(const char *origin_bin)
{
    int socketpairs[ORIGIN_CHANNELS][2];

    for (int channel_index = 0; channel_index < ORIGIN_CHANNELS;
         channel_index++) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, socketpairs[channel_index]) < 0) {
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
        for (int channel_index = 0; channel_index < ORIGIN_CHANNELS;
             channel_index++) {
            close(socketpairs[channel_index][0]);
            dup2(socketpairs[channel_index][1],
                 ORIGIN_FD_BASE + 2 * channel_index);
            dup2(socketpairs[channel_index][1],
                 ORIGIN_FD_BASE + 2 * channel_index + 1);
        }
        for (int channel_index = 0; channel_index < ORIGIN_CHANNELS;
             channel_index++) {
            if (socketpairs[channel_index][1] < ORIGIN_FD_BASE ||
                socketpairs[channel_index][1] >=
                    ORIGIN_FD_BASE + 2 * ORIGIN_CHANNELS)
                close(socketpairs[channel_index][1]);
        }
        execl(origin_bin, "origin_pipes", "--base-fd", "100", (char *)NULL);
        fprintf(stderr, "[proxy] exec %s failed: %s\n", origin_bin,
                strerror(errno));
        _exit(127);
    }

    g_proxy.origin_pid = pid;
    for (int channel_index = 0; channel_index < ORIGIN_CHANNELS;
         channel_index++) {
        close(socketpairs[channel_index][1]);
        struct channel *channel = &g_proxy.channels[channel_index];
        memset(channel, 0, sizeof(*channel));
        channel->fd = socketpairs[channel_index][0];
        channel->state = CH_FREE;
        channel_reset(channel);
    }
    return 0;
}

int channel_acquire(void)
{
    for (int channel_index = 0; channel_index < ORIGIN_CHANNELS;
         channel_index++) {
        if (g_proxy.channels[channel_index].state == CH_FREE)
            return channel_index;
    }
    return -1;
}

int channel_assign(int channel_index, int client_index, const char *data,
                   size_t length, const char *method, const char *request_line)
{
    struct channel *channel = &g_proxy.channels[channel_index];
    channel_reset(channel);
    channel->req = malloc(length);
    if (!channel->req) {
        channel->state = CH_FREE;
        return -1;
    }
    memcpy(channel->req, data, length);
    channel->req_len = length;
    channel->req_off = 0;
    snprintf(channel->method, sizeof(channel->method), "%s", method);
    snprintf(channel->request_line, sizeof(channel->request_line), "%s",
             request_line);
    channel->client_idx = client_index;
    channel->state = CH_ASSIGNED;
    return 0;
}

/* Origin communication failed: release the channel and give the waiting
 * client (if any) a 502. */
static void channel_fail(int channel_index)
{
    struct channel *channel = &g_proxy.channels[channel_index];
    int client_index = channel->client_idx;

    free(channel->req);
    channel->req = NULL;
    free(channel->resp);
    channel->resp = NULL;
    channel->resp_len = 0;
    channel->resp_cap = 0;

    close(channel->fd);
    channel->fd = -1;
    channel->state = CH_DEAD;
    channel_reset(channel);

    if (client_index >= 0) {
        struct client *client = &g_proxy.clients[client_index];
        if (client->active && client->state == CLIENT_WAITING_FOR_ORIGIN) {
            client->channel = -1;
            client_origin_failed(client_index);
        }
    }
    logf_("origin channel %d failed", channel_index);
}

static int channel_is_head(const struct channel *channel)
{
    return strcmp(channel->method, "HEAD") == 0;
}

static void channel_response_complete(int channel_index)
{
    struct channel *channel = &g_proxy.channels[channel_index];
    size_t total = channel->expected_total;
    int client_index = channel->client_idx;

    channel->state = CH_FREE;
    channel->client_idx = -1;

    if (client_index < 0) {
        /* client disconnected while the origin was working: discard */
        channel->resp_len = 0;
        logf_("origin channel %d: response discarded (client gone)",
              channel_index);
        return;
    }

    struct client *client = &g_proxy.clients[client_index];
    if (!client->active || client->state != CLIENT_WAITING_FOR_ORIGIN) {
        channel->resp_len = 0;
        return;
    }

    int cacheable =
        (strcmp(channel->method, "GET") == 0 || channel_is_head(channel)) &&
        http_response_status(channel->resp, channel->resp_len) == 200;
    if (cacheable)
        cache_store(channel->request_line, channel->resp, total);

    client->channel = -1;
    client_deliver_response(client_index, channel->resp, total);
    channel->resp_len = 0;
}

static void channel_on_writable(int channel_index)
{
    struct channel *channel = &g_proxy.channels[channel_index];

    while (channel->req_off < channel->req_len) {
        ssize_t sent = send(channel->fd, channel->req + channel->req_off,
                            channel->req_len - channel->req_off, SEND_FLAGS);
        if (sent < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            channel_fail(channel_index);
            return;
        }
        channel->req_off += (size_t)sent;
    }

    free(channel->req);
    channel->req = NULL;
    channel->state = CH_WAITING;
}

static void channel_on_readable(int channel_index)
{
    struct channel *channel = &g_proxy.channels[channel_index];
    int is_head = channel_is_head(channel);

    if (channel->state == CH_ASSIGNED) {
        /* origin must not talk before the full request was sent */
        channel_fail(channel_index);
        return;
    }

    if (channel->discard) {
        char scratch[8192];
        size_t want = channel->expected_total - channel->resp_len;
        if (want > sizeof(scratch))
            want = sizeof(scratch);
        ssize_t received = recv(channel->fd, scratch, want, 0);
        if (received == 0) {
            channel_fail(channel_index);
            return;
        }
        if (received < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            channel_fail(channel_index);
            return;
        }
        channel->resp_len += (size_t)received;
        if (channel->resp_len >= channel->expected_total) {
            logf_("origin channel %d: response exceeds MAX_RESPONSE_SIZE, "
                  "discarded", channel_index);
            channel->resp_len = 0;
            channel->discard = 0;
            if (channel->client_idx >= 0) {
                struct client *client =
                    &g_proxy.clients[channel->client_idx];
                if (client->active &&
                    client->state == CLIENT_WAITING_FOR_ORIGIN) {
                    client->channel = -1;
                    client_origin_failed(channel->client_idx);
                }
            }
            channel->state = CH_FREE;
            channel->client_idx = -1;
            channel->resp_len = 0;
        }
        return;
    }

    if (channel->resp_cap - channel->resp_len == 0) {
        size_t new_capacity =
            channel->resp_cap ? channel->resp_cap * 2 : RESP_CAP_FIRST;
        if (new_capacity > RESP_CAP_MAX)
            new_capacity = RESP_CAP_MAX;
        if (new_capacity == channel->resp_cap) {
            /* buffer at its cap but the response is not framed yet */
            channel_fail(channel_index);
            return;
        }
        char *new_buffer = realloc(channel->resp, new_capacity);
        if (!new_buffer) {
            channel_fail(channel_index);
            return;
        }
        channel->resp = new_buffer;
        channel->resp_cap = new_capacity;
    }

    ssize_t received = recv(channel->fd, channel->resp + channel->resp_len,
                            channel->resp_cap - channel->resp_len, 0);
    if (received == 0) {
        channel_fail(channel_index);
        return;
    }
    if (received < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        channel_fail(channel_index);
        return;
    }
    channel->resp_len += (size_t)received;

    size_t total = 0;
    enum http_frame_result frame_result =
        http_frame_response(channel->resp, channel->resp_len, is_head, &total);
    switch (frame_result) {
    case HTTP_NEED_MORE:
        return;
    case HTTP_BAD:
        channel_fail(channel_index);
        return;
    case HTTP_TOO_BIG:
        channel->discard = 1;
        channel->expected_total = total;
        return;
    case HTTP_COMPLETE:
        channel->expected_total = total;
        channel_response_complete(channel_index);
        return;
    }
}

void channel_on_revents(int channel_index, short revents)
{
    struct channel *channel = &g_proxy.channels[channel_index];

    if (channel->state == CH_FREE || channel->state == CH_DEAD)
        return;
    if (revents & POLLNVAL) {
        channel_fail(channel_index);
        return;
    }
    if (revents & POLLOUT)
        channel_on_writable(channel_index);
    if (channel->state == CH_FREE || channel->state == CH_DEAD)
        return;
    if (revents & (POLLIN | POLLHUP | POLLERR))
        channel_on_readable(channel_index);
}

void channel_release_client(int channel_index)
{
    struct channel *channel = &g_proxy.channels[channel_index];
    if (channel->state == CH_ASSIGNED || channel->state == CH_WAITING) {
        /* finish the exchange, then discard the response when it arrives */
        channel->client_idx = -1;
    }
}

void channels_shutdown(void)
{
    for (int channel_index = 0; channel_index < ORIGIN_CHANNELS;
         channel_index++) {
        struct channel *channel = &g_proxy.channels[channel_index];
        if (channel->fd >= 0) {
            close(channel->fd);
            channel->fd = -1;
        }
        free(channel->req);
        free(channel->resp);
        channel->req = NULL;
        channel->resp = NULL;
        channel->state = CH_DEAD;
    }
}
