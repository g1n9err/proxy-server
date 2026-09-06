#include "http_parse.h"
#include "proxy.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

long http_find_header_end(const char *buffer, size_t length)
{
    for (size_t offset = 0; offset + 1 < length; offset++) {
        if (buffer[offset] == '\n' && buffer[offset + 1] == '\n')
            return (long)offset;
    }
    return -1;
}

int http_parse_request_line(const char *buffer, size_t length,
                            char *method, char *request_line)
{
    size_t line_len = 0;
    while (line_len < length && buffer[line_len] != '\n')
        line_len++;
    if (line_len == 0 || line_len > MAX_REQUEST_LINE)
        return -1;

    memcpy(request_line, buffer, line_len);
    request_line[line_len] = '\0';
    if (request_line[line_len - 1] == '\r')
        request_line[line_len - 1] = '\0';

    char line_copy[MAX_REQUEST_LINE + 1];
    memcpy(line_copy, request_line, strlen(request_line) + 1);

    char *save_ptr = NULL;
    char *method_token = strtok_r(line_copy, " ", &save_ptr);
    char *target_token = strtok_r(NULL, " ", &save_ptr);
    char *version_token = strtok_r(NULL, " ", &save_ptr);
    if (!method_token || !target_token || !version_token)
        return -1;
    if (strtok_r(NULL, " ", &save_ptr) != NULL)
        return -1;
    if (strlen(method_token) > MAX_METHOD_LEN || strlen(target_token) == 0)
        return -1;

    strcpy(method, method_token);
    return 0;
}

int http_get_header(const char *buffer, size_t split, const char *name,
                    char *out, size_t out_cap)
{
    size_t name_len = strlen(name);
    size_t region_end = (split >= 1) ? split - 1 : 0; /* lines live in [0, split-1) */

    size_t start = 0;
    while (start < region_end) {
        const char *newline = memchr(buffer + start, '\n', region_end - start);
        if (!newline)
            newline = buffer + region_end; /* unterminated last line */
        size_t line_len = (size_t)(newline - (buffer + start));

        if (line_len > name_len &&
            strncasecmp(buffer + start, name, name_len) == 0 &&
            buffer[start + name_len] == ':') {
            const char *value = buffer + start + name_len + 1;
            size_t value_end = start + line_len;
            while (value < buffer + value_end &&
                   (*value == ' ' || *value == '\t'))
                value++;
            while (value_end > (size_t)(value - buffer) &&
                   (buffer[value_end - 1] == ' ' || buffer[value_end - 1] == '\t' ||
                    buffer[value_end - 1] == '\r'))
                value_end--;
            size_t value_length = value_end - (size_t)(value - buffer);
            if (value_length >= out_cap)
                return 0;
            memcpy(out, value, value_length);
            out[value_length] = '\0';
            return 1;
        }
        start += line_len + 1;
    }
    return 0;
}

long http_parse_cl_value(const char *value)
{
    if (!value || !*value)
        return -1;
    long parsed = 0;
    for (const char *cursor = value; *cursor; cursor++) {
        if (!isdigit((unsigned char)*cursor))
            return -1;
        if (parsed <= 100000000L)
            parsed = parsed * 10 + (*cursor - '0');
        /* values past the clamp stay above MAX_BODY_SIZE -> 413 */
    }
    return parsed;
}

const char *str_casestr(const char *haystack, size_t haystack_length,
                        const char *needle)
{
    size_t needle_length = strlen(needle);
    if (needle_length == 0 || haystack_length < needle_length)
        return NULL;
    for (size_t position = 0; position + needle_length <= haystack_length;
         position++) {
        size_t matched = 0;
        while (matched < needle_length &&
               tolower((unsigned char)haystack[position + matched]) ==
                   tolower((unsigned char)needle[matched]))
            matched++;
        if (matched == needle_length)
            return haystack + position;
    }
    return NULL;
}

int http_conn_value_is_close(const char *value)
{
    return str_casestr(value, strlen(value), "close") != NULL;
}

int http_response_status(const char *buffer, size_t length)
{
    char line[64];
    size_t line_len = 0;
    while (line_len < length && buffer[line_len] != '\n' &&
           line_len < sizeof(line) - 1)
        line_len++;
    memcpy(line, buffer, line_len);
    line[line_len] = '\0';

    char version[32];
    int code = -1;
    if (sscanf(line, "%31s %d", version, &code) == 2 &&
        strncasecmp(version, "HTTP/", 5) == 0)
        return code;
    return -1;
}

enum http_frame_result http_frame_response(const char *buffer, size_t length,
                                           int is_head, size_t *total_out)
{
    long header_end = http_find_header_end(buffer, length);
    if (header_end < 0) {
        if (length > MAX_HEADER_SIZE)
            return HTTP_BAD;
        return HTTP_NEED_MORE;
    }
    size_t split = (size_t)header_end + 2;

    if (http_response_status(buffer, length) <= 0)
        return HTTP_BAD;

    size_t content_length = 0;
    char value[64];
    if (http_get_header(buffer, split, "Content-Length", value, sizeof(value))) {
        long parsed = http_parse_cl_value(value);
        if (parsed < 0)
            return HTTP_BAD;
        content_length = (size_t)parsed;
    }

    size_t total = is_head ? split : split + content_length;
    if (total > MAX_RESPONSE_SIZE) {
        *total_out = total;
        return HTTP_TOO_BIG;
    }
    if (length < total)
        return HTTP_NEED_MORE;
    *total_out = total;
    return HTTP_COMPLETE;
}

int http_compose_for_client(const char *raw, size_t raw_length,
                            int close_connection, char **out,
                            size_t *out_length)
{
    long header_end = http_find_header_end(raw, raw_length);
    if (header_end < 0)
        return -1;
    size_t split = (size_t)header_end + 2;
    size_t region_end = split - 1;
    const char *connection_line = close_connection ? "Connection: close\n"
                                                   : "Connection: keep-alive\n";
    size_t connection_line_length = strlen(connection_line);

    /* upper bound: raw + our extra Connection line */
    char *composed = malloc(raw_length + connection_line_length + 1);
    if (!composed)
        return -1;

    size_t used = 0;
    size_t start = 0;
    while (start < region_end) {
        const char *newline = memchr(raw + start, '\n', region_end - start);
        size_t line_end = newline ? (size_t)(newline - raw) : region_end;
        int is_connection = (line_end - start > 11 &&
                             strncasecmp(raw + start, "Connection:", 11) == 0);
        if (!is_connection) {
            size_t copy_length = line_end - start;
            memcpy(composed + used, raw + start, copy_length);
            used += copy_length;
            composed[used++] = '\n';
        }
        start = line_end + (newline ? 1 : 0);
        if (!newline)
            break;
    }

    memcpy(composed + used, connection_line, connection_line_length);
    used += connection_line_length;
    composed[used++] = '\n';

    if (raw_length > split) {
        memcpy(composed + used, raw + split, raw_length - split);
        used += raw_length - split;
    }

    *out = composed;
    *out_length = used;
    return 0;
}
