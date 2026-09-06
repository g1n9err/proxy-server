/*
 * proxy.h — shared constants, state and cross-module declarations for the
 * multiplexed HTTP proxy (see instructions.txt).
 */

#ifndef PROXY_H
#define PROXY_H

#include <stddef.h>
#include <sys/socket.h>
#include <sys/types.h>

#define MAX_CLIENTS       10
#define MAX_HEADER_SIZE   4096
#define MAX_BODY_SIZE     8192
#define MAX_RESPONSE_SIZE (1024 * 1024)
#define MAX_CACHE_ENTRIES 10

#define MAX_REQUEST_LINE  255
#define MAX_METHOD_LEN    15
#define CLIENT_BUF_SIZE   (MAX_HEADER_SIZE + MAX_BODY_SIZE + 256)
#define CLIENT_DRAIN_CAP  (64 * 1024)

#define ORIGIN_CHANNELS   MAX_CLIENTS
#define ORIGIN_FD_BASE    100
#define CACHE_DIR         "cache"

#ifdef MSG_DONTWAIT
#define SEND_FLAGS MSG_DONTWAIT
#else
#define SEND_FLAGS 0
#endif

enum client_state {
    CLIENT_READING_REQUEST,
    CLIENT_WAITING_FOR_ORIGIN,
    CLIENT_SENDING_RESPONSE,
    CLIENT_DRAINING_CLOSE,
};

struct client {
    int active;
    int fd;
    enum client_state state;

    char in[CLIENT_BUF_SIZE];
    size_t in_len;

    char method[MAX_METHOD_LEN + 1];
    char request_line[MAX_REQUEST_LINE + 1];
    int content_length;
    int connection_close;

    char *out;
    size_t out_len;
    size_t out_off;
    int close_after_send;

    size_t drain_left;   /* known bytes left to discard before close */
    int drain_until_eof; /* discard until EOF */
    size_t drained;

    int channel;         /* index into channels[] or -1 */
};

enum channel_state {
    CH_FREE,
    CH_ASSIGNED, /* sending the request to the origin */
    CH_WAITING,  /* request sent, waiting for the origin response */
    CH_DEAD,
};

struct channel {
    int fd;
    enum channel_state state;
    int client_idx; /* owner or -1, response will be discarded */

    char method[MAX_METHOD_LEN + 1];
    char request_line[MAX_REQUEST_LINE + 1];

    char *req;
    size_t req_len;
    size_t req_off;

    char *resp;
    size_t resp_len;
    size_t resp_cap;
    int discard;          /* response too big */
    size_t expected_total;
};

struct proxy_ctx {
    int listen_fd;
    struct client clients[MAX_CLIENTS];
    struct channel channels[ORIGIN_CHANNELS];
    pid_t origin_pid;
};

extern struct proxy_ctx g_proxy;

/* proxy_main.c */
#ifdef __GNUC__
__attribute__((format(printf, 1, 2)))
#endif
void logf_(const char *fmt, ...);

/* proxy_clients.c */
void clients_init(void);
void client_accept(void);
void client_on_revents(int client_index, short revents);
void client_close(int client_index);
int  client_deliver_response(int client_index, const char *raw,
                             size_t raw_length);
void client_origin_failed(int client_index);

/* proxy_origin.c */
int  origin_spawn(const char *origin_bin);
int  channel_acquire(void);
int  channel_assign(int channel_index, int client_index, const char *data,
                    size_t length, const char *method,
                    const char *request_line);
void channel_on_revents(int channel_index, short revents);
void channel_release_client(int channel_index);
void channels_shutdown(void);

#endif /* PROXY_H */
