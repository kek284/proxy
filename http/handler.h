#ifndef HTTP_HANDLER_H
#define HTTP_HANDLER_H

#include "../cache/cache.h"

typedef struct {
    int client;
    Cache *cache;
} ClientArgs;

void *handle_client(void *arg);

#endif
