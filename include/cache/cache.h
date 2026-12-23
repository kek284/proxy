#ifndef PROXY_CACHE_H
#define PROXY_CACHE_H

#include <stddef.h>
#include <pthread.h>

enum { CACHE_INITIAL_BUCKET_COUNT = 64 };

typedef struct CacheEntry CacheEntry;
typedef struct CacheIndex CacheIndex;
typedef struct {
    CacheIndex **buckets;
    size_t bucket_count;
    size_t entry_count;
    size_t cleanup_bucket;
    pthread_mutex_t lock;
} Cache;

int cache_init(Cache *cache);
CacheEntry *cache_get_entry(Cache *cache, const char *url, const char *headers);
int cache_serve(int client, CacheEntry *entry);
void cache_release(Cache *cache, CacheEntry *entry);

#endif
