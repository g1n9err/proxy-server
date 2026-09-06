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

static void entry_clear(struct cache_entry *entry)
{
    unlink(entry->filename);
    memset(entry, 0, sizeof(*entry));
    entry->used = 0;
}

void cache_init(void)
{
    if (mkdir(CACHE_DIR, 0755) < 0 && errno != EEXIST)
        perror("mkdir " CACHE_DIR);

    DIR *directory = opendir(CACHE_DIR);
    if (directory) {
        struct dirent *entry;
        while ((entry = readdir(directory)) != NULL) {
            if (strncmp(entry->d_name, "cache_", 6) == 0) {
                char path[512];
                snprintf(path, sizeof(path), CACHE_DIR "/%s", entry->d_name);
                unlink(path);
            }
        }
        closedir(directory);
    }
    memset(entries, 0, sizeof(entries));
    entry_count = 0;
    insert_counter = 0;
    file_counter = 0;
}

int cache_lookup(const char *request_line)
{
    for (int entry_index = 0; entry_index < MAX_CACHE_ENTRIES; entry_index++) {
        if (entries[entry_index].used &&
            strcmp(entries[entry_index].request_line, request_line) == 0)
            return entry_index;
    }
    return -1;
}

int cache_load(int entry, char **out, size_t *out_length)
{
    if (entry < 0 || entry >= MAX_CACHE_ENTRIES || !entries[entry].used)
        return -1;

    int fd = open(entries[entry].filename, O_RDONLY);
    if (fd < 0)
        return -1;

    char *buffer = malloc(MAX_RESPONSE_SIZE + 1);
    if (!buffer) {
        close(fd);
        return -1;
    }

    size_t bytes_read = 0;
    while (bytes_read < MAX_RESPONSE_SIZE) {
        ssize_t read_bytes = read(fd, buffer + bytes_read,
                                  MAX_RESPONSE_SIZE - bytes_read);
        if (read_bytes < 0) {
            if (errno == EINTR)
                continue;
            free(buffer);
            close(fd);
            return -1;
        }
        if (read_bytes == 0)
            break;
        bytes_read += (size_t)read_bytes;
    }
    close(fd);

    *out = buffer;
    *out_length = bytes_read;
    return 0;
}

void cache_store(const char *request_line, const char *data, size_t length)
{
    int slot = cache_lookup(request_line);
    if (slot >= 0) {
        /* identical concurrent misses: replace, never duplicate */
        entry_clear(&entries[slot]);
        entry_count--;
    }

    if (slot < 0 && entry_count == MAX_CACHE_ENTRIES) {
        int oldest = -1;
        for (int entry_index = 0; entry_index < MAX_CACHE_ENTRIES;
             entry_index++) {
            if (entries[entry_index].used &&
                (oldest < 0 ||
                 entries[entry_index].insertion_order <
                     entries[oldest].insertion_order))
                oldest = entry_index;
        }
        if (oldest < 0)
            return;
        logf_("cache: FIFO evicted \"%s\" (%s)", entries[oldest].request_line,
              entries[oldest].filename);
        entry_clear(&entries[oldest]);
        entry_count--;
    }

    if (slot < 0) {
        for (int entry_index = 0; entry_index < MAX_CACHE_ENTRIES;
             entry_index++) {
            if (!entries[entry_index].used) {
                slot = entry_index;
                break;
            }
        }
    }
    if (slot < 0)
        return;

    struct cache_entry *entry = &entries[slot];
    snprintf(entry->filename, sizeof(entry->filename),
             CACHE_DIR "/cache_%04lu.dat", file_counter++);

    int fd = open(entry->filename, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        perror("cache_store open");
        return;
    }
    size_t offset = 0;
    while (offset < length) {
        ssize_t written = write(fd, data + offset, length - offset);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            perror("cache_store write");
            close(fd);
            unlink(entry->filename);
            return;
        }
        offset += (size_t)written;
    }
    close(fd);

    snprintf(entry->request_line, sizeof(entry->request_line), "%s",
             request_line);
    entry->insertion_order = ++insert_counter;
    entry->used = 1;
    entry_count++;
    logf_("cache: stored \"%s\" -> %s", request_line, entry->filename);
}

void cache_shutdown(void)
{
    for (int entry_index = 0; entry_index < MAX_CACHE_ENTRIES; entry_index++) {
        if (entries[entry_index].used)
            entry_clear(&entries[entry_index]);
    }
}
