#ifndef PROXY_CACHE_H
#define PROXY_CACHE_H

typedef struct CacheEntry CacheEntry;
typedef struct CacheContainer CacheContainer;
typedef struct {
    CacheContainer *container;
} Cache;

typedef enum {
    CACHE_SERVE_FAILED = -1,
    CACHE_SERVE_INTERRUPTED = 0,
    CACHE_SERVE_COMPLETE = 1
} CacheServeResult;

int cache_init(Cache *cache);
CacheEntry *cache_get_entry(Cache *cache, const char *url, const char *headers);
CacheServeResult cache_serve(int client, CacheEntry *entry);
void cache_release(Cache *cache, CacheEntry *entry);

#endif
