#include "proxy_cache.h"
#include "proxy.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

struct cache_entry {
    int used;
    char request_line[MAX_REQUEST_LINE + 1];
    char filename[256];
    unsigned long insertion_order;
};

static struct cache_entry entries[MAX_CACHE_ENTRIES];
static int entry_count;
static unsigned long insert_counter;
static unsigned long file_counter;

static void entry_clear(struct cache_entry *e)
{
    unlink(e->filename);
    memset(e, 0, sizeof(*e));
    e->used = 0;
}

void cache_init(void)
{
    if (mkdir(CACHE_DIR, 0755) < 0 && errno != EEXIST)
        perror("mkdir " CACHE_DIR);

    DIR *d = opendir(CACHE_DIR);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "cache_", 6) == 0) {
                char path[512];
                snprintf(path, sizeof(path), CACHE_DIR "/%s", de->d_name);
                unlink(path);
            }
        }
        closedir(d);
    }
    memset(entries, 0, sizeof(entries));
    entry_count = 0;
    insert_counter = 0;
    file_counter = 0;
}

int cache_lookup(const char *request_line)
{
    for (int i = 0; i < MAX_CACHE_ENTRIES; i++) {
        if (entries[i].used && strcmp(entries[i].request_line, request_line) == 0)
            return i;
    }
    return -1;
}

int cache_load(int entry, char **out, size_t *out_len)
{
    if (entry < 0 || entry >= MAX_CACHE_ENTRIES || !entries[entry].used)
        return -1;

    int fd = open(entries[entry].filename, O_RDONLY);
    if (fd < 0)
        return -1;

    char *buf = malloc(MAX_RESPONSE_SIZE + 1);
    if (!buf) {
        close(fd);
        return -1;
    }

    size_t got = 0;
    while (got < MAX_RESPONSE_SIZE) {
        ssize_t n = read(fd, buf + got, MAX_RESPONSE_SIZE - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            free(buf);
            close(fd);
            return -1;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    close(fd);

    *out = buf;
    *out_len = got;
    return 0;
}

void cache_store(const char *request_line, const char *data, size_t len)
{
    int slot = -1;
    if (entry_count == MAX_CACHE_ENTRIES) {
        int oldest = -1;
        for (int i = 0; i < MAX_CACHE_ENTRIES; i++) {
            if (entries[i].used && (oldest < 0 ||
                entries[i].insertion_order < entries[oldest].insertion_order))
                oldest = i;
        }
        if (oldest < 0)
            return;
        logf_("cache: FIFO evicted \"%s\" (%s)", entries[oldest].request_line,
              entries[oldest].filename);
        entry_clear(&entries[oldest]);
        entry_count--;
    }

    for (int i = 0; i < MAX_CACHE_ENTRIES; i++) {
        if (!entries[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0)
        return;

    struct cache_entry *e = &entries[slot];
    snprintf(e->filename, sizeof(e->filename), CACHE_DIR "/cache_%04lu.dat",
             file_counter++);

    int fd = open(e->filename, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        perror("cache_store open");
        return;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            perror("cache_store write");
            close(fd);
            unlink(e->filename);
            return;
        }
        off += (size_t)n;
    }
    close(fd);

    snprintf(e->request_line, sizeof(e->request_line), "%s", request_line);
    e->insertion_order = ++insert_counter;
    e->used = 1;
    entry_count++;
    logf_("cache: stored \"%s\" -> %s", request_line, e->filename);
}

void cache_shutdown(void)
{
    for (int i = 0; i < MAX_CACHE_ENTRIES; i++) {
        if (entries[i].used)
            entry_clear(&entries[i]);
    }
}
