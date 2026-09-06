/*  Runs with built-in defaults: port 8080, origin binary
    serv_cl/simulators/origin_pipes. */

#include "proxy.h"
#include "proxy_cache.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEFAULT_PORT     8080
#define DEFAULT_ORIGIN   "serv_cl/simulators/origin_pipes"
#define POLL_TIMEOUT_MS  250

struct proxy_ctx g_proxy;

static volatile sig_atomic_t stop_requested = 0;

static void handle_stop_signal(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static void reap_children(void)
{
    pid_t reaped;
    while ((reaped = waitpid(-1, NULL, WNOHANG)) > 0) {
        if (reaped == g_proxy.origin_pid)
            g_proxy.origin_pid = -1;
    }
}

void logf_(const char *fmt, ...)
{
    static const char prefix[] = "[proxy] ";
    char buffer[1024];
    va_list ap;
    size_t used = sizeof(prefix) - 1;

    memcpy(buffer, prefix, used);
    va_start(ap, fmt);
    int length = vsnprintf(buffer + used, sizeof(buffer) - used - 1, fmt, ap);
    va_end(ap);
    if (length < 0)
        return;
    if ((size_t)length > sizeof(buffer) - used - 1)
        length = (int)(sizeof(buffer) - used - 1);
    used += (size_t)length;
    buffer[used++] = '\n';
    (void)write(STDERR_FILENO, buffer, used);
}

static int make_listener(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    int option_value = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &option_value,
               sizeof(option_value));

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons((unsigned short)port);

    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("bind");
        close(fd);
        return -1;
    }
    if (listen(fd, 16) < 0) {
        perror("listen");
        close(fd);
        return -1;
    }
    return fd;
}

static short client_poll_events(const struct client *client)
{
    switch (client->state) {
    case CLIENT_READING_REQUEST:
    case CLIENT_WAITING_FOR_ORIGIN:
    case CLIENT_DRAINING_CLOSE:
        return POLLIN;
    case CLIENT_SENDING_RESPONSE:
        return POLLOUT;
    }
    return 0;
}

static short channel_poll_events(const struct channel *channel)
{
    switch (channel->state) {
    case CH_ASSIGNED:
        return POLLOUT;
    case CH_WAITING:
        return POLLIN;
    case CH_FREE:
    case CH_DEAD:
        break;
    }
    return 0;
}

static void graceful_shutdown(void)
{
    close(g_proxy.listen_fd);
    g_proxy.listen_fd = -1;

    for (int client_index = 0; client_index < MAX_CLIENTS; client_index++) {
        if (g_proxy.clients[client_index].active)
            client_close(client_index);
    }
    channels_shutdown();

    if (g_proxy.origin_pid > 0) {
        kill(g_proxy.origin_pid, SIGTERM);
        waitpid(g_proxy.origin_pid, NULL, 0);
    }
    cache_shutdown();
    logf_("proxy stopped");
}

int main()
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, handle_stop_signal);
    signal(SIGTERM, handle_stop_signal);

    memset(&g_proxy, 0, sizeof(g_proxy));
    g_proxy.listen_fd = -1;
    g_proxy.origin_pid = -1;
    clients_init();
    cache_init();

    g_proxy.listen_fd = make_listener(DEFAULT_PORT);
    if (g_proxy.listen_fd < 0)
        return 1;

    if (origin_spawn(DEFAULT_ORIGIN) < 0) {
        close(g_proxy.listen_fd);
        return 1;
    }

    logf_("listening on port %d (max %d clients)", DEFAULT_PORT, MAX_CLIENTS);
    logf_("origin server pid %d (%s)", (int)g_proxy.origin_pid, DEFAULT_ORIGIN);

    struct pollfd poll_fds[1 + MAX_CLIENTS + ORIGIN_CHANNELS];

    while (!stop_requested) {
        reap_children();

        poll_fds[0].fd = g_proxy.listen_fd;
        poll_fds[0].events = POLLIN;
        poll_fds[0].revents = 0;

        for (int client_index = 0; client_index < MAX_CLIENTS; client_index++) {
            struct client *client = &g_proxy.clients[client_index];
            poll_fds[1 + client_index].fd = client->active ? client->fd : -1;
            poll_fds[1 + client_index].events =
                client->active ? client_poll_events(client) : 0;
            poll_fds[1 + client_index].revents = 0;
        }
        for (int channel_index = 0; channel_index < ORIGIN_CHANNELS;
             channel_index++) {
            struct channel *channel = &g_proxy.channels[channel_index];
            short events = channel_poll_events(channel);
            poll_fds[1 + MAX_CLIENTS + channel_index].fd =
                (events && channel->fd >= 0) ? channel->fd : -1;
            poll_fds[1 + MAX_CLIENTS + channel_index].events = events;
            poll_fds[1 + MAX_CLIENTS + channel_index].revents = 0;
        }

        int ready = poll(poll_fds, (nfds_t)(1 + MAX_CLIENTS + ORIGIN_CHANNELS),
                         POLL_TIMEOUT_MS);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            break;
        }

        if (poll_fds[0].revents & POLLIN)
            client_accept();

        for (int client_index = 0; client_index < MAX_CLIENTS; client_index++) {
            short revents = poll_fds[1 + client_index].revents;
            if (poll_fds[1 + client_index].fd >= 0 && revents)
                client_on_revents(client_index, revents);
        }
        for (int channel_index = 0; channel_index < ORIGIN_CHANNELS;
             channel_index++) {
            short revents = poll_fds[1 + MAX_CLIENTS + channel_index].revents;
            if (poll_fds[1 + MAX_CLIENTS + channel_index].fd >= 0 && revents)
                channel_on_revents(channel_index, revents);
        }
    }

    graceful_shutdown();
    return 0;
}
