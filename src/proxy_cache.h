/*
 * proxy_cache.h — file-based FIFO cache for eligible responses.
 */

#ifndef PROXY_CACHE_H
#define PROXY_CACHE_H

#include <stddef.h>

void cache_init(void);
int  cache_lookup(const char *request_line);
int  cache_load(int entry, char **out, size_t *out_length);
void cache_store(const char *request_line, const char *data, size_t length);
void cache_shutdown(void);

#endif /* PROXY_CACHE_H */
