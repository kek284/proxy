#ifndef PROXY_CACHE_H
#define PROXY_CACHE_H

typedef struct CacheEntry CacheEntry;

CacheEntry *cache_get_entry(const char *url, const char *headers);
int cache_serve(int client, CacheEntry *entry);
void cache_release(CacheEntry *entry);

#endif
