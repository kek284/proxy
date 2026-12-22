#ifndef HTTP_FORWARD_H
#define HTTP_FORWARD_H

#include "http/request.h"

/* -1: upstream failed before replying, 0: transfer interrupted, 1: complete. */
int forward_request(int client, const Request *request, const char *url,
                    const char *body, size_t body_size);

#endif
