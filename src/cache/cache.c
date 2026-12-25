#define _POSIX_C_SOURCE 200809L

#include "cache/cache.h"

#include "container/hash_map.h"
#include "http/request.h"
#include "net/net.h"

#include <errno.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

enum {
    CACHE_BUFFER_SIZE = 16384,
    CACHE_SECONDS = 10,
    CACHE_CLEANUP_INTERVAL_REQUESTS = 64,
    HASH_INITIAL_VALUE = 5381,
    HASH_MULTIPLIER = 33,
    HASH_REQUEST_SEPARATOR = 0xff,
    CACHE_KEY_TERMINATORS_SIZE = 2,
    CACHE_INITIAL_REFERENCE_COUNT = 2
};

#define CACHE_TEMP_FILE_TEMPLATE "/tmp/proxy-cache-XXXXXX"

//CacheEntry хранит загруженный ответ и состояние его загрузки
struct CacheEntry {
    char *host;
    char *port;
    char *path;
    atomic_size_t references;
    int file;
    size_t ready;
    bool finished;
    bool failed;
    struct timespec expires;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    char data[];
};

typedef struct {
    const char *url;
    const char *headers;
    size_t url_size;
} CacheKeyView;

/* View стоит первым, чтобы те же hash/equal принимали ключ запроса и запись. */
typedef struct {
    CacheKeyView view;
    char data[];
} CacheKey;

struct CacheContainer {
    HashMap *entries;
    size_t requests_since_cleanup;
    pthread_mutex_t lock;
};

/* Ошибка pthread-функции означает сломанную синхронизацию: продолжать работу нельзя. */
static void check_pthread_result(int error, const char *operation)
{
    if (error) {
        fprintf(stderr, "%s: %s\n", operation, strerror(error));
        abort();
    }
}

static void lock_mutex(pthread_mutex_t *mutex)
{
    check_pthread_result(pthread_mutex_lock(mutex), "pthread_mutex_lock");
}

static void unlock_mutex(pthread_mutex_t *mutex)
{
    check_pthread_result(pthread_mutex_unlock(mutex), "pthread_mutex_unlock");
}

static void notify_waiters(pthread_cond_t *condition)
{
    check_pthread_result(pthread_cond_broadcast(condition), "pthread_cond_broadcast");
}

static void wait_for_change(pthread_cond_t *condition, pthread_mutex_t *mutex)
{
    check_pthread_result(pthread_cond_wait(condition, mutex), "pthread_cond_wait");
}

/* Если detach не сработал, join сохраняет корректное владение ресурсами потока. */
static void detach_download_thread(pthread_t thread)
{
    int error = pthread_detach(thread);
    if (!error)
        return;

    fprintf(stderr, "pthread_detach: %s\n", strerror(error));
    error = pthread_join(thread, NULL);
    if (error)
        fprintf(stderr, "pthread_join after detach failure: %s\n", strerror(error));
}

static unsigned int cache_key_hash(const void *opaque_key);
static int cache_key_equal(const void *first, const void *second);

static bool time_reached(struct timespec now, struct timespec deadline)
{
    return now.tv_sec > deadline.tv_sec ||
           (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec);
}

static bool entry_expired(CacheEntry *entry, struct timespec now)
{
    lock_mutex(&entry->lock);
    bool expired = entry->finished &&
                   (entry->failed || time_reached(now, entry->expires));
    unlock_mutex(&entry->lock);
    return expired;
}

// Освобождаем запись целиком. строки лежат рядом с самой записью в одном блоке
static void destroy_entry(CacheEntry *entry)
{
    if (close(entry->file) < 0)
        perror("close cache file");
    check_pthread_result(pthread_mutex_destroy(&entry->lock), "pthread_mutex_destroy");
    check_pthread_result(pthread_cond_destroy(&entry->changed), "pthread_cond_destroy");
    free(entry);
}

/* У записи есть ссылка от таблицы и по одной от каждого активного клиента. */
static void release_entry_reference(CacheEntry *entry)
{
    size_t previous = atomic_fetch_sub_explicit(&entry->references, 1,
                                                memory_order_acq_rel);
    if (previous == 0) {
        fprintf(stderr, "CacheEntry reference count became negative\n");
        abort();
    }
    if (previous == 1)
        destroy_entry(entry);
}

static void retain_entry_reference(CacheEntry *entry)
{
    size_t previous = atomic_fetch_add_explicit(&entry->references, 1,
                                                memory_order_relaxed);
    if (previous == SIZE_MAX) {
        fprintf(stderr, "CacheEntry reference count overflow\n");
        abort();
    }
}

static void destroy_entry_value(void *value)
{
    release_entry_reference(value);
}

static int remove_expired_entry(void *key, void *value, void *context)
{
    (void)key;
    CacheEntry *entry = value;
    struct timespec now = *(struct timespec *)context;

    return entry_expired(entry, now);
}

static void finish_download(CacheEntry *entry, bool failed)
{
    struct timespec now;
    if (!failed && clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        failed = true;

    lock_mutex(&entry->lock);
    entry->failed = failed;
    entry->finished = true;
    if (!failed) {
        entry->expires.tv_sec = now.tv_sec + CACHE_SECONDS;
        entry->expires.tv_nsec = now.tv_nsec;
    }
    notify_waiters(&entry->changed);
    unlock_mutex(&entry->lock);
}

/* Поток загрузки публикует байты только после записи их во временный файл. */
typedef struct {
    CacheKey *key;
    CacheEntry *entry;
} DownloadArgs;

static void *download(void *arg)
{
    DownloadArgs *download_args = arg;
    CacheKey *key = download_args->key;
    CacheEntry *entry = download_args->entry;
    free(download_args);
    int origin = INVALID_FILE_DESCRIPTOR;
    bool failed = true;
    size_t offset = 0;
    char request[REQUEST_SIZE];
    char authority[REQUEST_SIZE];
    char buffer[CACHE_BUFFER_SIZE];

    origin = net_connect_origin(entry->host, entry->port);
    if (origin == INVALID_FILE_DESCRIPTOR)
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
                                "GET %s " HTTP_VERSION_10 HTTP_CRLF "Host: %s" HTTP_CRLF
                                "Connection: close" HTTP_CRLF "%s" HTTP_CRLF,
                                entry->path, authority, key->view.headers);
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

        lock_mutex(&entry->lock);
        entry->ready = offset;
        notify_waiters(&entry->changed);
        unlock_mutex(&entry->lock);
    }

    failed = offset == 0;

finish:
    if (origin != INVALID_FILE_DESCRIPTOR && close(origin) < 0)
        perror("close origin socket");
    finish_download(entry, failed);
    return NULL;
}

int cache_init(Cache *cache)
{
    cache->container = NULL;
    CacheContainer *container = calloc(1, sizeof(*container));
    if (!container)
        return ENOMEM;

    int error = pthread_mutex_init(&container->lock, NULL);
    if (error) {
        free(container);
        return error;
    }

    container->entries = hash_map_create(
        cache_key_hash, cache_key_equal, free, destroy_entry_value);
    if (!container->entries) {
        check_pthread_result(pthread_mutex_destroy(&container->lock),
                             "pthread_mutex_destroy");
        free(container);
        return ENOMEM;
    }

    cache->container = container;
    return 0;
}

static unsigned int hash_text(unsigned int hash, const char *text)
{
    const unsigned char *byte = (const unsigned char *)text;
    while (*byte) {
        hash = hash * HASH_MULTIPLIER ^ *byte;
        byte++;
    }
    return hash;
}

static unsigned int cache_key_hash(const void *opaque_key)
{
    const CacheKeyView *key = opaque_key;
    unsigned int hash = hash_text(HASH_INITIAL_VALUE, key->url);
    hash = hash * HASH_MULTIPLIER ^ HASH_REQUEST_SEPARATOR;
    return hash_text(hash, key->headers);
}

static int cache_key_equal(const void *first, const void *second)
{
    const CacheKeyView *left = first;
    const CacheKeyView *right = second;
    return left->url_size == right->url_size &&
           memcmp(left->url, right->url, left->url_size) == 0 &&
           strcmp(left->headers, right->headers) == 0;
}

static CacheKey *create_cache_key(const char *url, size_t url_size,
                                  const char *headers, size_t headers_size)
{
    size_t allocation_size = sizeof(CacheKey) + url_size + headers_size +
                             CACHE_KEY_TERMINATORS_SIZE;
    CacheKey *key = malloc(allocation_size);
    if (!key)
        return NULL;

    char *position = key->data;
    key->view.url_size = url_size;
    key->view.url = position;
    memcpy(position, url, url_size + 1);
    position += url_size + 1;
    key->view.headers = position;
    memcpy(position, headers, headers_size + 1);
    return key;
}

CacheEntry *cache_get_entry(Cache *cache, const char *url, const char *headers)
{
    CacheContainer *container = cache->container;
    if (!container)
        return NULL;

    size_t url_size = strlen(url);
    size_t headers_size = strlen(headers);
    CacheKeyView request_key = {
        .url = url,
        .headers = headers,
        .url_size = url_size,
    };
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return NULL;

    lock_mutex(&container->lock);
    container->requests_since_cleanup++;
    if (container->requests_since_cleanup >= CACHE_CLEANUP_INTERVAL_REQUESTS) {
        hash_map_remove_if(container->entries, remove_expired_entry, &now);
        container->requests_since_cleanup = 0;
    }

    CacheEntry *existing = hash_map_lookup(container->entries, &request_key);
    if (existing) {
        if (entry_expired(existing, now)) {
            if (!hash_map_remove(container->entries, &request_key)) {
                fprintf(stderr, "Cache entry disappeared while cache was locked\n");
                abort();
            }
        } else {
            retain_entry_reference(existing);
            unlock_mutex(&container->lock);
            return existing;
        }
    }

    char parsed_storage[URL_PARTS_STORAGE_SIZE];
    UrlParts parts;
    if (request_parse_url(url, parsed_storage, sizeof(parsed_storage), &parts) < 0) {
        unlock_mutex(&container->lock);
        return NULL;
    }

    size_t host_size = strlen(parts.host) + 1;
    size_t port_size = strlen(parts.port) + 1;
    size_t path_size = strlen(parts.path) + 1;
    size_t entry_size = host_size + port_size + path_size;
    CacheEntry *entry = calloc(1, sizeof(*entry) + entry_size);
    if (!entry) {
        unlock_mutex(&container->lock);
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
    entry->file = INVALID_FILE_DESCRIPTOR;

    char filename[] = CACHE_TEMP_FILE_TEMPLATE;
    entry->file = mkstemp(filename);
    if (entry->file == INVALID_FILE_DESCRIPTOR) {
        free(entry);
        unlock_mutex(&container->lock);
        return NULL;
    }
    if (unlink(filename) < 0) {
        perror("unlink cache file");
        if (close(entry->file) < 0)
            perror("close cache file");
        free(entry);
        unlock_mutex(&container->lock);
        return NULL;
    }

    int error = pthread_mutex_init(&entry->lock, NULL);
    if (error) {
        fprintf(stderr, "pthread_mutex_init: %s\n", strerror(error));
        if (close(entry->file) < 0)
            perror("close cache file");
        free(entry);
        unlock_mutex(&container->lock);
        return NULL;
    }
    error = pthread_cond_init(&entry->changed, NULL);
    if (error) {
        fprintf(stderr, "pthread_cond_init: %s\n", strerror(error));
        check_pthread_result(pthread_mutex_destroy(&entry->lock),
                             "pthread_mutex_destroy");
        if (close(entry->file) < 0)
            perror("close cache file");
        free(entry);
        unlock_mutex(&container->lock);
        return NULL;
    }

    CacheKey *key = create_cache_key(url, url_size, headers, headers_size);
    DownloadArgs *download_args = malloc(sizeof(*download_args));
    if (!key || !download_args) {
        free(key);
        free(download_args);
        destroy_entry(entry);
        unlock_mutex(&container->lock);
        return NULL;
    }

    atomic_init(&entry->references, CACHE_INITIAL_REFERENCE_COUNT);
    download_args->key = key;
    download_args->entry = entry;
    hash_map_insert(container->entries, key, entry);

    pthread_t thread;
    error = pthread_create(&thread, NULL, download, download_args);
    if (error) {
        fprintf(stderr, "pthread_create: %s\n", strerror(error));
        free(download_args);
        finish_download(entry, true);
    } else {
        detach_download_thread(thread);
    }
    unlock_mutex(&container->lock);
    return entry;
}

CacheServeResult cache_serve(int client, CacheEntry *entry)
{
    size_t offset = 0;
    char buffer[CACHE_BUFFER_SIZE];
    for (;;) {
        lock_mutex(&entry->lock);
        while (offset == entry->ready && !entry->finished)
            wait_for_change(&entry->changed, &entry->lock);

        size_t available = entry->ready - offset;
        bool failed = entry->failed;
        bool finished = entry->finished;
        unlock_mutex(&entry->lock);

        if (available) {
            size_t amount = available < sizeof(buffer) ? available : sizeof(buffer);
            ssize_t count = pread(entry->file, buffer, amount, (off_t)offset);
            if (count <= 0 || net_send_all(client, buffer, (size_t)count) < 0)
                return CACHE_SERVE_INTERRUPTED;
            offset += (size_t)count;
        } else if (finished) {
            return failed && offset == 0 ? CACHE_SERVE_FAILED : CACHE_SERVE_COMPLETE;
        }
    }
}

void cache_release(Cache *cache, CacheEntry *entry)
{
    CacheContainer *container = cache->container;
    lock_mutex(&container->lock);
    release_entry_reference(entry);
    unlock_mutex(&container->lock);
}
