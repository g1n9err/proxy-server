#include "http_parse.h"
#include "proxy.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

long http_find_header_end(const char *buf, size_t len)
{
    for (size_t i = 0; i + 1 < len; i++) {
        if (buf[i] == '\n' && buf[i + 1] == '\n')
            return (long)i;
    }
    return -1;
}

int http_parse_request_line(const char *buf, size_t len,
                            char *method, char *request_line)
{
    size_t line_len = 0;
    while (line_len < len && buf[line_len] != '\n')
        line_len++;
    if (line_len == 0 || line_len > MAX_REQUEST_LINE)
        return -1;

    memcpy(request_line, buf, line_len);
    request_line[line_len] = '\0';
    if (request_line[line_len - 1] == '\r')
        request_line[line_len - 1] = '\0';

    char tmp[MAX_REQUEST_LINE + 1];
    memcpy(tmp, request_line, strlen(request_line) + 1);

    char *save = NULL;
    char *m = strtok_r(tmp, " ", &save);
    char *t = strtok_r(NULL, " ", &save);
    char *v = strtok_r(NULL, " ", &save);
    if (!m || !t || !v)
        return -1;
    if (strtok_r(NULL, " ", &save) != NULL)
        return -1;
    if (strlen(m) > MAX_METHOD_LEN || strlen(t) == 0)
        return -1;

    strcpy(method, m);
    return 0;
}

int http_get_header(const char *buf, size_t split, const char *name,
                    char *out, size_t out_cap)
{
    size_t name_len = strlen(name);
    size_t region_end = (split >= 1) ? split - 1 : 0; /* lines live in [0, split-1) */

    size_t start = 0;
    while (start < region_end) {
        const char *nl = memchr(buf + start, '\n', region_end - start);
        if (!nl)
            nl = buf + region_end; /* unterminated last line */
        size_t line_len = (size_t)(nl - (buf + start));

        if (line_len > name_len &&
            strncasecmp(buf + start, name, name_len) == 0 &&
            buf[start + name_len] == ':') {
            const char *v = buf + start + name_len + 1;
            size_t v_end = start + line_len;
            while (v < buf + v_end && (*v == ' ' || *v == '\t'))
                v++;
            while (v_end > (size_t)(v - buf) &&
                   (buf[v_end - 1] == ' ' || buf[v_end - 1] == '\t' ||
                    buf[v_end - 1] == '\r'))
                v_end--;
            size_t v_len = v_end - (size_t)(v - buf);
            if (v_len >= out_cap)
                return 0;
            memcpy(out, v, v_len);
            out[v_len] = '\0';
            return 1;
        }
        start += line_len + 1;
    }
    return 0;
}

long http_parse_cl_value(const char *v)
{
    if (!v || !*v)
        return -1;
    long n = 0;
    for (const char *p = v; *p; p++) {
        if (!isdigit((unsigned char)*p))
            return -1;
        n = n * 10 + (*p - '0');
        if (n > 100000000L)
            return -1;
    }
    return n;
}

const char *str_casestr(const char *hay, size_t hay_len, const char *needle)
{
    size_t n_len = strlen(needle);
    if (n_len == 0 || hay_len < n_len)
        return NULL;
    for (size_t i = 0; i + n_len <= hay_len; i++) {
        size_t j = 0;
        while (j < n_len &&
               tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j]))
            j++;
        if (j == n_len)
            return hay + i;
    }
    return NULL;
}

int http_conn_value_is_close(const char *v)
{
    return str_casestr(v, strlen(v), "close") != NULL;
}

int http_response_status(const char *buf, size_t len)
{
    char line[64];
    size_t line_len = 0;
    while (line_len < len && buf[line_len] != '\n' && line_len < sizeof(line) - 1)
        line_len++;
    memcpy(line, buf, line_len);
    line[line_len] = '\0';

    char ver[32];
    int code = -1;
    if (sscanf(line, "%31s %d", ver, &code) == 2 && strncasecmp(ver, "HTTP/", 5) == 0)
        return code;
    return -1;
}

enum http_frame_result http_frame_response(const char *buf, size_t len,
                                           int is_head, size_t *total_out)
{
    long he = http_find_header_end(buf, len);
    if (he < 0) {
        if (len > MAX_HEADER_SIZE)
            return HTTP_BAD;
        return HTTP_NEED_MORE;
    }
    size_t split = (size_t)he + 2;

    if (http_response_status(buf, len) <= 0)
        return HTTP_BAD;

    size_t cl = 0;
    char v[64];
    if (http_get_header(buf, split, "Content-Length", v, sizeof(v))) {
        long n = http_parse_cl_value(v);
        if (n < 0)
            return HTTP_BAD;
        cl = (size_t)n;
    }

    size_t total = is_head ? split : split + cl;
    if (total > MAX_RESPONSE_SIZE) {
        *total_out = total;
        return HTTP_TOO_BIG;
    }
    if (len < total)
        return HTTP_NEED_MORE;
    *total_out = total;
    return HTTP_COMPLETE;
}

int http_compose_for_client(const char *raw, size_t raw_len, int close_conn,
                            char **out, size_t *out_len)
{
    long he = http_find_header_end(raw, raw_len);
    if (he < 0)
        return -1;
    size_t split = (size_t)he + 2;
    size_t region_end = split - 1;
    const char *conn_line = close_conn ? "Connection: close\n"
                                        : "Connection: keep-alive\n";
    size_t conn_len = strlen(conn_line);

    /* upper bound: raw + our extra Connection line */
    char *res = malloc(raw_len + conn_len + 1);
    if (!res)
        return -1;

    size_t used = 0;
    size_t start = 0;
    while (start < region_end) {
        const char *nl = memchr(raw + start, '\n', region_end - start);
        size_t line_end = nl ? (size_t)(nl - raw) : region_end;
        int is_conn = (line_end - start > 11 &&
                       strncasecmp(raw + start, "Connection:", 11) == 0);
        if (!is_conn) {
            size_t copy_len = line_end - start;
            memcpy(res + used, raw + start, copy_len);
            used += copy_len;
            res[used++] = '\n';
        }
        start = line_end + (nl ? 1 : 0);
        if (!nl)
            break;
    }

    memcpy(res + used, conn_line, conn_len);
    used += conn_len;
    res[used++] = '\n';

    if (raw_len > split) {
        memcpy(res + used, raw + split, raw_len - split);
        used += raw_len - split;
    }

    *out = res;
    *out_len = used;
    return 0;
}
