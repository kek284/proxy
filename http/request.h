#ifndef HTTP_REQUEST_H
#define HTTP_REQUEST_H

#include <stddef.h>

enum { REQUEST_SIZE = 32768 };

typedef struct {
    char method[16];
    char target[REQUEST_SIZE];
    char host[REQUEST_SIZE];
    char version[16];
    char headers[REQUEST_SIZE];
} Request;

typedef struct {
    const char *host;
    const char *port;
    const char *path;
} UrlParts;

int request_parse(char *text, Request *request);
char *request_url(const Request *request);
int request_parse_url(const char *url, char *storage, size_t storage_size,
                      UrlParts *parts);

#endif
