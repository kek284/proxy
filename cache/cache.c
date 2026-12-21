#define _POSIX_C_SOURCE 200809L

#include "cache.h"

#include "../http/request.h"
#include "../net/net.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

enum { BUFFER_SIZE = 16384, CACHE_SECONDS = 10 };

typedef struct CacheEntry {
    char *key;
    char *host;
    char *port;
    char *path;
    char *headers;
    int file;
    size_t ready;
    int finished;
    int failed;
    size_t users;
    time_t expires;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    struct CacheEntry *next;
} CacheEntry;

static CacheEntry *cache;
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

/* Один загрузчик пишет в файл, затем сообщает клиентам, сколько байтов готово. */
static void *download(void *arg)
{
    CacheEntry *entry = arg;
    int origin = net_connect_origin(entry->host, entry->port);
    if (origin < 0)
        goto failed;
    net_set_socket_timeout(origin);

    char request[REQUEST_SIZE];
    char authority[REQUEST_SIZE];
    int authority_size;
    if (strchr(entry->host, ':')) {
        authority_size = strcmp(entry->port, "80") == 0
            ? snprintf(authority, sizeof(authority), "[%s]", entry->host)
            : snprintf(authority, sizeof(authority), "[%s]:%s", entry->host, entry->port);
    } else {
        authority_size = strcmp(entry->port, "80") == 0
            ? snprintf(authority, sizeof(authority), "%s", entry->host)
            : snprintf(authority, sizeof(authority), "%s:%s", entry->host, entry->port);
    }
    int length = authority_size < 0 || (size_t)authority_size >= sizeof(authority)
        ? -1
        : snprintf(request, sizeof(request),
                   "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n%s\r\n",
                   entry->path, authority, entry->headers);
    if (length < 0 || (size_t)length >= sizeof(request) ||
        net_send_all(origin, request, (size_t)length) < 0) {
        close(origin);
        goto failed;
    }

    char buffer[BUFFER_SIZE];
    size_t offset = 0;

    while(1) {
        ssize_t count = recv(origin, buffer, sizeof(buffer), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0) {
            close(origin);
            goto failed;
        }
        if (count == 0)
            break;

        size_t written = 0;
        while (written < (size_t)count) {
            ssize_t result = pwrite(entry->file, buffer + written, (size_t)count - written, (off_t)(offset + written));
            if (result < 0 && errno == EINTR)
                continue;
            if (result <= 0) {
                close(origin);
                goto failed;
            }
            written += (size_t)result;
        }
        offset += (size_t)count;
        pthread_mutex_lock(&entry->lock);
        entry->ready = offset;
        pthread_cond_broadcast(&entry->changed);
        pthread_mutex_unlock(&entry->lock);
    }
    close(origin);
    if (offset == 0)
        goto failed;

    pthread_mutex_lock(&entry->lock);
    entry->finished = 1;
    entry->expires = time(NULL) + CACHE_SECONDS;
    pthread_cond_broadcast(&entry->changed);
    pthread_mutex_unlock(&entry->lock);
    return NULL;

failed:
    pthread_mutex_lock(&entry->lock);
    entry->failed = 1;
    entry->finished = 1;
    pthread_cond_broadcast(&entry->changed);
    pthread_mutex_unlock(&entry->lock);
    return NULL;
}

CacheEntry *cache_get_entry(const char *url, const char *headers)
{
    size_t key_size = strlen(url) + strlen(headers) + 2;
    char *key = malloc(key_size);
    if (!key)
        return NULL;
    snprintf(key, key_size, "%s\n%s", url, headers);

    pthread_mutex_lock(&cache_lock);
    time_t now = time(NULL);
    CacheEntry **link = &cache;
    while (*link) {
        CacheEntry *entry = *link;
        pthread_mutex_lock(&entry->lock);
        
        int expired = entry->finished &&
                      (entry->failed || (entry->expires && entry->expires <= now));
        pthread_mutex_unlock(&entry->lock);
        if (expired && entry->users == 0) {
            *link = entry->next;
            close(entry->file);
            pthread_mutex_destroy(&entry->lock);
            pthread_cond_destroy(&entry->changed);
            free(entry->host);
            free(entry->port);
            free(entry->path);
            free(entry->headers);
            free(entry->key);
            free(entry);
            continue;
        }
        if (!expired && strcmp(entry->key, key) == 0) {
            entry->users++;
            pthread_mutex_unlock(&cache_lock);
            free(key);
            return entry;
        }
        link = &entry->next;
    }

    CacheEntry *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        pthread_mutex_unlock(&cache_lock);
        free(key);
        return NULL;
    }
    entry->key = key;
    entry->headers = strdup(headers);
    entry->file = -1;
    char filename[] = "/tmp/proxy-cache-XXXXXX";
    entry->file = mkstemp(filename);
    
    if (entry->file >= 0)
        unlink(filename);
    
    int valid = entry->headers && entry->file >= 0 &&
                request_parse_url(url, &entry->host, &entry->port, &entry->path) == 0;
    if (!valid || pthread_mutex_init(&entry->lock, NULL) != 0) {
        if (entry->file >= 0)
            close(entry->file);
        free(entry->key);
        free(entry->headers);
        free(entry->host);
        free(entry->port);
        free(entry->path);
        free(entry);
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }
    if (pthread_cond_init(&entry->changed, NULL) != 0) {
        pthread_mutex_destroy(&entry->lock);
        close(entry->file);
        free(entry->key);
        free(entry->headers);
        free(entry->host);
        free(entry->port);
        free(entry->path);
        free(entry);
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }
    entry->next = cache;
    entry->users = 1;
    cache = entry;

    pthread_t thread;
    int error = pthread_create(&thread, NULL, download, entry);
    if (error) {
        entry->failed = entry->finished = 1;
    } else {
        pthread_detach(thread);
    }
    pthread_mutex_unlock(&cache_lock);
    return entry;
}

int cache_serve(int client, CacheEntry *entry)
{
    size_t offset = 0;
    char buffer[BUFFER_SIZE];
    while (1) {
        pthread_mutex_lock(&entry->lock);
        while (offset == entry->ready && !entry->finished)
            pthread_cond_wait(&entry->changed, &entry->lock);
        
        size_t available = entry->ready - offset;
        int failed = entry->failed;
        int finished = entry->finished;
        pthread_mutex_unlock(&entry->lock);

        if (available) {
            size_t amount = available < sizeof(buffer) ? available : sizeof(buffer);
            ssize_t count = pread(entry->file, buffer, amount, (off_t)offset);
            
            if (count <= 0 || net_send_all(client, buffer, (size_t)count) < 0)
                return 0;
            offset += (size_t)count;
        } else if (finished) {
            return failed && offset == 0 ? -1 : 1;
        }
    }
}

void cache_release(CacheEntry *entry)
{
    pthread_mutex_lock(&cache_lock);
    entry->users--;
    pthread_mutex_unlock(&cache_lock);
}
