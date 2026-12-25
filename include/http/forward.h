#ifndef HTTP_FORWARD_H
#define HTTP_FORWARD_H

#include "http/request.h"

typedef enum {
    FORWARD_FAILED,
    FORWARD_INTERRUPTED,
    FORWARD_COMPLETE
} ForwardResult;

ForwardResult forward_request(int client, const Request *request, const char *url,
                              const char *body, size_t body_size);

#endif
