#define _POSIX_C_SOURCE 200809L

#include "cache/cache.h"

#include "http/request.h"
#include "net/net.h"

#include <errno.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

enum { BUFFER_SIZE = 16384, CACHE_SECONDS = 10 };

//CacheEntry хранит загруженный ответ и состояние его загрузки
struct CacheEntry {
    char *host;
    char *port;
    char *path;
    int file;
    size_t ready;
    size_t users;
    bool finished;
    bool failed;
    struct timespec expires;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    char data[];
};

//Индекс хранит ключ запроса и ссылку на отдельную запись с ответом
struct CacheIndex {
    char *key;
    char *headers;
    size_t url_size;
    size_t hash;
    CacheEntry *entry;
    CacheIndex *next;
    char data[];
};

static bool time_reached(struct timespec now, struct timespec deadline)
{
    return now.tv_sec > deadline.tv_sec ||
           (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec);
}

static bool entry_expired(CacheEntry *entry, struct timespec now)
{
    pthread_mutex_lock(&entry->lock);
    bool expired = entry->finished &&
                   (entry->failed || time_reached(now, entry->expires));
    pthread_mutex_unlock(&entry->lock);
    return expired;
}

// Освобождаем запись целиком. строки лежат рядом с самой записью в одном блоке
static void destroy_entry(CacheEntry *entry)
{
    close(entry->file);
    pthread_mutex_destroy(&entry->lock);
    pthread_cond_destroy(&entry->changed);
    free(entry);
}

// Вызывается под cache->lock для одной корзины хеш-таблицы
static void remove_expired_entries(Cache *cache, size_t bucket,
                                   struct timespec now)
{
    CacheIndex **link = &cache->buckets[bucket];
    while (*link) {
        CacheIndex *index = *link;
        CacheEntry *entry = index->entry;
        /* Клиентов нет, а entry_expired проверяет finished под entry->lock */
        if (entry->users == 0 && entry_expired(entry, now)) {
            *link = index->next;
            destroy_entry(entry);
            free(index);
            cache->entry_count--;
        } else {
            link = &index->next;
        }
    }
}

static void finish_download(CacheEntry *entry, bool failed)
{
    struct timespec now;
    if (!failed && clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        failed = true;

    pthread_mutex_lock(&entry->lock);
    entry->failed = failed;
    entry->finished = true;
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
    CacheIndex *index = arg;
    CacheEntry *entry = index->entry;
    int origin = -1;
    bool failed = true;
    size_t offset = 0;
    char request[REQUEST_SIZE];
    char authority[REQUEST_SIZE];
    char buffer[BUFFER_SIZE];

    origin = net_connect_origin(entry->host, entry->port);
    if (origin < 0)
        goto finish;
    if (net_set_socket_timeout(origin) < 0)
        goto finish;

    UrlParts parts = {
        .host = entry->host,
        .port = entry->port,
        .path = entry->path,
    };
    int authority_size = request_format_authority(authority, sizeof(authority), &parts);
    if (authority_size < 0 || (size_t)authority_size >= sizeof(authority))
        goto finish;

    int request_size = snprintf(request, sizeof(request),
                                "GET %s HTTP/1.0\r\nHost: %s\r\n"
                                "Connection: close\r\n%s\r\n",
                                entry->path, authority, index->headers);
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
    cache->bucket_count = CACHE_INITIAL_BUCKET_COUNT;
    cache->entry_count = 0;
    cache->cleanup_bucket = 0;
    cache->buckets = calloc(cache->bucket_count, sizeof(*cache->buckets));
    if (!cache->buckets)
        return ENOMEM;

    int error = pthread_mutex_init(&cache->lock, NULL);
    if (error) {
        free(cache->buckets);
        cache->buckets = NULL;
    }
    return error;
}

static bool same_request(const CacheIndex *index, const char *url,
                         size_t url_size, const char *headers, size_t hash)
{
    return index->hash == hash && index->url_size == url_size &&
           memcmp(index->key, url, url_size) == 0 &&
           index->key[url_size] == '\n' &&
           strcmp(index->headers, headers) == 0;
}

static size_t hash_text(size_t hash, const char *text)
{
    const unsigned char *byte = (const unsigned char *)text;
    while (*byte) {
        hash = hash * 33u ^ *byte;
        byte++;
    }
    return hash;
}

static size_t request_hash(const char *url, const char *headers)
{
    size_t hash = hash_text(5381u, url);
    hash = hash * 33u ^ 0xffu;
    return hash_text(hash, headers);
}

/* Очищаем корзину и ищем ключ за один проход под cache->lock */
static CacheEntry *find_entry(Cache *cache, size_t bucket, const char *url,
                              size_t url_size, const char *headers,
                              size_t hash, struct timespec now)
{
    CacheIndex **link = &cache->buckets[bucket];
    while (*link) {
        CacheIndex *index = *link;
        CacheEntry *entry = index->entry;
        if (entry->users == 0 && entry_expired(entry, now)) {
            *link = index->next;
            destroy_entry(entry);
            free(index);
            cache->entry_count--;
            continue;
        }
        if (same_request(index, url, url_size, headers, hash)) {
            entry->users++;
            return entry;
        }
        link = &index->next;
    }
    return NULL;
}

/* Удваиваем число корзин, когда цепочки начинают расти */
static void grow_table(Cache *cache)
{
    if (cache->entry_count / cache->bucket_count < 2)
        return;

    size_t new_count = cache->bucket_count * 2;
    if (new_count <= cache->bucket_count)
        return;

    CacheIndex **new_buckets = calloc(new_count, sizeof(*new_buckets));
    if (!new_buckets)
        return;

    for (size_t i = 0; i < cache->bucket_count; i++) {
        CacheIndex *index = cache->buckets[i];
        while (index) {
            CacheIndex *next = index->next;
            size_t bucket = index->hash % new_count;
            index->next = new_buckets[bucket];
            new_buckets[bucket] = index;
            index = next;
        }
    }

    free(cache->buckets);
    cache->buckets = new_buckets;
    cache->bucket_count = new_count;
    cache->cleanup_bucket = 0;
}

CacheEntry *cache_get_entry(Cache *cache, const char *url, const char *headers)
{
    size_t url_size = strlen(url);
    size_t headers_size = strlen(headers);
    size_t hash = request_hash(url, headers);
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return NULL;

    pthread_mutex_lock(&cache->lock);
    size_t bucket = hash % cache->bucket_count;
    size_t cleanup_bucket = cache->cleanup_bucket;
    cache->cleanup_bucket = (cache->cleanup_bucket + 1) % cache->bucket_count;
    if (cleanup_bucket != bucket)
        remove_expired_entries(cache, cleanup_bucket, now);

    CacheEntry *existing = find_entry(cache, bucket, url, url_size, headers,
                                      hash, now);
    if (existing) {
        pthread_mutex_unlock(&cache->lock);
        return existing;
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
    size_t entry_size = host_size + port_size + path_size;
    CacheEntry *entry = calloc(1, sizeof(*entry) + entry_size);
    if (!entry) {
        pthread_mutex_unlock(&cache->lock);
        return NULL;
    }

    char *position = entry->data;
    entry->host = position;
    memcpy(position, parts.host, host_size);
    position += host_size;
    entry->port = position;
    memcpy(position, parts.port, port_size);
    position += port_size;
    entry->path = position;
    memcpy(position, parts.path, path_size);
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

    size_t index_size = url_size + headers_size + 2;
    CacheIndex *index = calloc(1, sizeof(*index) + index_size);
    if (!index) {
        destroy_entry(entry);
        pthread_mutex_unlock(&cache->lock);
        return NULL;
    }
    index->key = index->data;
    memcpy(index->key, url, url_size);
    index->key[url_size] = '\n';
    index->headers = index->key + url_size + 1;
    memcpy(index->headers, headers, headers_size + 1);
    index->url_size = url_size;
    index->hash = hash;
    index->entry = entry;

    entry->users = 1;
    bucket = hash % cache->bucket_count;
    index->next = cache->buckets[bucket];
    cache->buckets[bucket] = index;
    cache->entry_count++;
    grow_table(cache);

    pthread_t thread;
    int error = pthread_create(&thread, NULL, download, index);
    if (error) {
        finish_download(entry, true);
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
        bool failed = entry->failed;
        bool finished = entry->finished;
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
