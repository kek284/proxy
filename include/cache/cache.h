#ifndef PROXY_CACHE_H
#define PROXY_CACHE_H

#include <pthread.h>

typedef struct CacheEntry CacheEntry;
typedef struct {
    CacheEntry *entries;
    pthread_mutex_t lock;
} Cache;

int cache_init(Cache *cache);
CacheEntry *cache_get_entry(Cache *cache, const char *url, const char *headers);
int cache_serve(int client, CacheEntry *entry);
void cache_release(Cache *cache, CacheEntry *entry);

#endif
