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

struct CacheEntry {
    char *key;
    char *host;
    char *port;
    char *path;
    char *headers;
    int file;
    size_t url_size;
    size_t ready;
    size_t users;
    int finished;
    int failed;
    struct timespec expires;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    struct CacheEntry *next;
    char data[];
};

static int time_reached(struct timespec now, struct timespec deadline)
{
    return now.tv_sec > deadline.tv_sec ||
           (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec);
}

static int entry_expired(CacheEntry *entry, struct timespec now)
{
    pthread_mutex_lock(&entry->lock);
    int expired = entry->finished &&
                  (entry->failed || time_reached(now, entry->expires));
    pthread_mutex_unlock(&entry->lock);
    return expired;
}

/* Освобождаем запись целиком: строки лежат рядом с самой записью в одном блоке. */
static void destroy_entry(CacheEntry *entry)
{
    close(entry->file);
    pthread_mutex_destroy(&entry->lock);
    pthread_cond_destroy(&entry->changed);
    free(entry);
}

/* Удаление вынесено отдельно, чтобы обход кэша оставался понятным. */
static void remove_expired_entries(Cache *cache, struct timespec now)
{
    CacheEntry **link = &cache->entries;
    while (*link) {
        CacheEntry *entry = *link;
        if (entry->users == 0 && entry_expired(entry, now)) {
            *link = entry->next;
            destroy_entry(entry);
        } else {
            link = &entry->next;
        }
    }
}

static void finish_download(CacheEntry *entry, int failed)
{
    struct timespec now;
    if (!failed && clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        failed = 1;

    pthread_mutex_lock(&entry->lock);
    entry->failed = failed;
    entry->finished = 1;
    if (!failed) {
        entry->expires.tv_sec = now.tv_sec + CACHE_SECONDS;
        entry->expires.tv_nsec = now.tv_nsec;
    }
    pthread_cond_broadcast(&entry->changed);
    pthread_mutex_unlock(&entry->lock);
}

/* Поток загрузки публикует байты только после записи их во временный файл. */
static void *download(void *arg)
{
    CacheEntry *entry = arg;
    int origin = -1;
    int failed = 1;
    size_t offset = 0;
    char request[REQUEST_SIZE];
    char authority[REQUEST_SIZE];
    char buffer[BUFFER_SIZE];

    origin = net_connect_origin(entry->host, entry->port);
    if (origin < 0)
        goto finish;
    if (net_set_socket_timeout(origin) < 0)
        goto finish;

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
    if (authority_size < 0 || (size_t)authority_size >= sizeof(authority))
        goto finish;

    int request_size = snprintf(request, sizeof(request),
                                "GET %s HTTP/1.0\r\nHost: %s\r\n"
                                "Connection: close\r\n%s\r\n",
                                entry->path, authority, entry->headers);
    if (request_size < 0 || (size_t)request_size >= sizeof(request) ||
        net_send_all(origin, request, (size_t)request_size) < 0)
        goto finish;

    for (;;) {
        ssize_t count = recv(origin, buffer, sizeof(buffer), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            goto finish;
        if (count == 0)
            break;

        size_t written = 0;
        while (written < (size_t)count) {
            ssize_t result = pwrite(entry->file, buffer + written,
                                    (size_t)count - written,
                                    (off_t)(offset + written));
            if (result < 0 && errno == EINTR)
                continue;
            if (result <= 0)
                goto finish;
            written += (size_t)result;
        }
        offset += (size_t)count;

        pthread_mutex_lock(&entry->lock);
        entry->ready = offset;
        pthread_cond_broadcast(&entry->changed);
        pthread_mutex_unlock(&entry->lock);
    }

    failed = offset == 0;

finish:
    if (origin >= 0)
        close(origin);
    finish_download(entry, failed);
    return NULL;
}

int cache_init(Cache *cache)
{
    cache->entries = NULL;
    return pthread_mutex_init(&cache->lock, NULL);
}

static int same_request(const CacheEntry *entry, const char *url,
                        size_t url_size, const char *headers)
{
    return entry->url_size == url_size &&
           memcmp(entry->key, url, url_size) == 0 &&
           entry->key[url_size] == '\n' &&
           strcmp(entry->headers, headers) == 0;
}

CacheEntry *cache_get_entry(Cache *cache, const char *url, const char *headers)
{
    size_t url_size = strlen(url);
    size_t headers_size = strlen(headers);
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return NULL;

    pthread_mutex_lock(&cache->lock);
    remove_expired_entries(cache, now);
    for (CacheEntry *entry = cache->entries; entry; entry = entry->next) {
        if (same_request(entry, url, url_size, headers)) {
            entry->users++;
            pthread_mutex_unlock(&cache->lock);
            return entry;
        }
    }

    char parsed_storage[REQUEST_SIZE + 8];
    UrlParts parts;
    if (request_parse_url(url, parsed_storage, sizeof(parsed_storage), &parts) < 0) {
        pthread_mutex_unlock(&cache->lock);
        return NULL;
    }

    size_t host_size = strlen(parts.host) + 1;
    size_t port_size = strlen(parts.port) + 1;
    size_t path_size = strlen(parts.path) + 1;
    size_t storage_size = url_size + headers_size + host_size + port_size + path_size + 2;
    CacheEntry *entry = calloc(1, sizeof(*entry) + storage_size);
    if (!entry) {
        pthread_mutex_unlock(&cache->lock);
        return NULL;
    }

    char *position = entry->data;
    entry->key = position;
    memcpy(position, url, url_size);
    position[url_size] = '\n';
    position += url_size + 1;
    entry->headers = position;
    memcpy(position, headers, headers_size + 1);
    position += headers_size + 1;
    entry->host = position;
    memcpy(position, parts.host, host_size);
    position += host_size;
    entry->port = position;
    memcpy(position, parts.port, port_size);
    position += port_size;
    entry->path = position;
    memcpy(position, parts.path, path_size);
    entry->url_size = url_size;
    entry->file = -1;

    char filename[] = "/tmp/proxy-cache-XXXXXX";
    entry->file = mkstemp(filename);
    if (entry->file >= 0)
        unlink(filename);
    if (entry->file < 0 || pthread_mutex_init(&entry->lock, NULL) != 0) {
        if (entry->file >= 0)
            close(entry->file);
        free(entry);
        pthread_mutex_unlock(&cache->lock);
        return NULL;
    }
    if (pthread_cond_init(&entry->changed, NULL) != 0) {
        pthread_mutex_destroy(&entry->lock);
        close(entry->file);
        free(entry);
        pthread_mutex_unlock(&cache->lock);
        return NULL;
    }

    entry->users = 1;
    entry->next = cache->entries;
    cache->entries = entry;

    pthread_t thread;
    int error = pthread_create(&thread, NULL, download, entry);
    if (error) {
        finish_download(entry, 1);
    } else {
        pthread_detach(thread);
    }
    pthread_mutex_unlock(&cache->lock);
    return entry;
}

int cache_serve(int client, CacheEntry *entry)
{
    size_t offset = 0;
    char buffer[BUFFER_SIZE];
    for (;;) {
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

void cache_release(Cache *cache, CacheEntry *entry)
{
    pthread_mutex_lock(&cache->lock);
    entry->users--;
    pthread_mutex_unlock(&cache->lock);
}
