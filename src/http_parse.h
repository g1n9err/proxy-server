/*
 * http_parse.h — LF-framed simplified HTTP parsing helpers.
 * Protocol rules (agreed with the course simulators): lines end with '\n',
 * the header section ends with an empty line ("\n\n"), body length comes
 * from Content-Length.
 */

#ifndef HTTP_PARSE_H
#define HTTP_PARSE_H

#include <stddef.h>

enum http_frame_result {
    HTTP_NEED_MORE = 0,
    HTTP_COMPLETE,
    HTTP_TOO_BIG,
    HTTP_BAD,
};

/* Offset of the first '\n' of the "\n\n" header terminator, or -1. */
long http_find_header_end(const char *buffer, size_t length);

/* Parse "METHOD TARGET VERSION" from buffer. Returns 0 on success. */
int http_parse_request_line(const char *buffer, size_t length,
                            char *method, char *request_line);

/* Case-insensitive header lookup within the header section.
 * split = offset where the body starts (after the LF).
 * Returns 1 found, 0 not found. */
int http_get_header(const char *buffer, size_t split, const char *name,
                    char *out, size_t out_cap);

/* Strict decimal parse; -1 on non-digits, oversized values clamped. */
long http_parse_cl_value(const char *value);

int http_conn_value_is_close(const char *value);

/* Status code of a response ("HTTP/1.1 200 OK"), or -1. */
int http_response_status(const char *buffer, size_t length);

/* Frame an origin response accumulated in buffer.
 * is_head: the request was HEAD.
 * On COMPLETE and TOO_BIG, *total_out receives the expected total size. */
enum http_frame_result http_frame_response(const char *buffer, size_t length,
                                           int is_head, size_t *total_out);

/* Rebuild a complete raw response with a Connection header matching the
 * client's request. Returns 0 and fills a heap buffer, or -1. */
int http_compose_for_client(const char *raw, size_t raw_length,
                            int close_connection, char **out,
                            size_t *out_length);

/* Case-insensitive substring search over haystack[0..haystack_length). */
const char *str_casestr(const char *haystack, size_t haystack_length,
                        const char *needle);

#endif /* HTTP_PARSE_H */
