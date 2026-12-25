#ifndef HTTP_REQUEST_H
#define HTTP_REQUEST_H

#include <stdbool.h>
#include <stddef.h>

#define HTTP_METHOD_MAX_LENGTH 15
#define HTTP_TARGET_MAX_LENGTH 32767
#define HTTP_VERSION_MAX_LENGTH 15
#define REQUEST_SIZE (HTTP_TARGET_MAX_LENGTH + 1)
#define HTTP_SCHEME "http://"
#define HTTP_DEFAULT_PORT "80"
#define HTTP_SCHEME_LENGTH (sizeof(HTTP_SCHEME) - sizeof(char))
#define HTTP_VERSION_10 "HTTP/1.0"
#define HTTP_VERSION_11 "HTTP/1.1"
#define HTTP_EXPECT_CONTINUE "100-continue"
#define HTTP_ROOT_PATH "/"
#define HTTP_CRLF "\r\n"
#define HTTP_CRLF_LENGTH (sizeof(HTTP_CRLF) - sizeof(char))
#define HTTP_HEADER_END "\r\n\r\n"
#define HTTP_HEADER_END_LENGTH (sizeof(HTTP_HEADER_END) - sizeof(char))
#define HTTP_CONTINUE_RESPONSE HTTP_VERSION_11 " 100 Continue" HTTP_HEADER_END
#define URL_PARTS_STORAGE_SIZE (REQUEST_SIZE + sizeof(HTTP_SCHEME))

enum { REQUEST_LINE_FIELD_COUNT = 3, DECIMAL_BASE = 10 };

typedef struct {
    char method[HTTP_METHOD_MAX_LENGTH + 1];
    char target[HTTP_TARGET_MAX_LENGTH + 1];
    char host[REQUEST_SIZE];
    char version[HTTP_VERSION_MAX_LENGTH + 1];
    char headers[REQUEST_SIZE];
    size_t content_length;
    bool has_content_length;
    bool expect_continue;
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
int request_format_authority(char *buffer, size_t size, const UrlParts *parts);

#endif
