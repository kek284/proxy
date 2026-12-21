#ifndef HTTP_REQUEST_H
#define HTTP_REQUEST_H

enum { REQUEST_SIZE = 32768 };

typedef struct {
    char method[16];
    char target[REQUEST_SIZE];
    char host[REQUEST_SIZE];
    char version[16];
    char headers[REQUEST_SIZE];
} Request;

int request_parse(char *text, Request *request);
char *request_url(const Request *request);
int request_parse_url(const char *url, char **host, char **port, char **path);

#endif
