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

static void handle_stop_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

void logf_(const char *fmt, ...)
{
    va_list ap;
    fputs("[proxy] ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static int make_listener(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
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

static short client_poll_events(const struct client *c)
{
    switch (c->state) {
    case CLIENT_READING_REQUEST:
    case CLIENT_WAITING_FOR_ORIGIN:
    case CLIENT_DRAINING_CLOSE:
        return POLLIN;
    case CLIENT_SENDING_RESPONSE:
        return POLLOUT;
    }
    return 0;
}

static short channel_poll_events(const struct channel *h)
{
    switch (h->state) {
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

    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g_proxy.clients[i].active)
            client_close(i);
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
    setvbuf(stderr, NULL, _IOLBF, 0);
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

    struct pollfd pfds[1 + MAX_CLIENTS + ORIGIN_CHANNELS];

    while (!stop_requested) {
        pfds[0].fd = g_proxy.listen_fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;

        for (int i = 0; i < MAX_CLIENTS; i++) {
            struct client *c = &g_proxy.clients[i];
            pfds[1 + i].fd = c->active ? c->fd : -1;
            pfds[1 + i].events = c->active ? client_poll_events(c) : 0;
            pfds[1 + i].revents = 0;
        }
        for (int i = 0; i < ORIGIN_CHANNELS; i++) {
            struct channel *h = &g_proxy.channels[i];
            short ev = channel_poll_events(h);
            pfds[1 + MAX_CLIENTS + i].fd = (ev && h->fd >= 0) ? h->fd : -1;
            pfds[1 + MAX_CLIENTS + i].events = ev;
            pfds[1 + MAX_CLIENTS + i].revents = 0;
        }

        int n = poll(pfds, (nfds_t)(1 + MAX_CLIENTS + ORIGIN_CHANNELS),
                     POLL_TIMEOUT_MS);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            break;
        }

        if (pfds[0].revents & POLLIN)
            client_accept();

        for (int i = 0; i < MAX_CLIENTS; i++) {
            short rev = pfds[1 + i].revents;
            if (pfds[1 + i].fd >= 0 && rev)
                client_on_revents(i, rev);
        }
        for (int i = 0; i < ORIGIN_CHANNELS; i++) {
            short rev = pfds[1 + MAX_CLIENTS + i].revents;
            if (pfds[1 + MAX_CLIENTS + i].fd >= 0 && rev)
                channel_on_revents(i, rev);
        }
    }

    graceful_shutdown();
    return 0;
}
