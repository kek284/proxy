#define _POSIX_C_SOURCE 200809L

#include "http/handler.h"

#include "http/forward.h"
#include "net/net.h"
#include "http/request.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
    ERROR_RESPONSE_BUFFER_SIZE = 256,
    HTTP_STATUS_BAD_REQUEST = 400,
    HTTP_STATUS_NOT_IMPLEMENTED = 501,
    HTTP_STATUS_BAD_GATEWAY = 502
};

static void error_response(int client, int code, const char *message)
{
    char response[ERROR_RESPONSE_BUFFER_SIZE];
    int size = snprintf(response, sizeof(response),
                        HTTP_VERSION_10 " %d %s" HTTP_CRLF
                        "Connection: close" HTTP_HEADER_END "%s\n",
                        code, message, message);
    if (size < 0 || (size_t)size >= sizeof(response)) {
        fprintf(stderr, "Could not format HTTP error response\n");
        return;
    }
    if (net_send_all(client, response, (size_t)size) < 0)
        perror("send HTTP error response");
}

void *handle_client(void *arg)
{
    ClientArgs *client_args = arg;
    int client = client_args->client;
    Cache cache = client_args->cache;
    free(arg);
    char request[REQUEST_SIZE];
    size_t used = 0;
    bool complete = false;

    if (net_set_socket_timeout(client) < 0) {
        perror("client socket timeout");
        if (close(client) < 0)
            perror("close client socket");
        return NULL;
    }
    while (used < sizeof(request) - sizeof(char)) {
        ssize_t count = recv(client, request + used,
                             sizeof(request) - used - sizeof(char), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        
        used += (size_t)count;
        request[used] = '\0';
        if (strstr(request, HTTP_HEADER_END)) {
            complete = true;
            break;
        }
    }
    request[used] = '\0';
    char *header_end = strstr(request, HTTP_HEADER_END);
    size_t body_offset = header_end ?
                         (size_t)(header_end + HTTP_HEADER_END_LENGTH - request) : used;

    Request parsed;
    char *url = NULL;

    if (!complete || request_parse(request, &parsed) < 0) {
        error_response(client, HTTP_STATUS_BAD_REQUEST, "Bad Request");
    } else if (strcmp(parsed.method, "CONNECT") == 0) {
        error_response(client, HTTP_STATUS_NOT_IMPLEMENTED, "Not Implemented");
    } else {
        url = request_url(&parsed);
        
        if (!url) {
            error_response(client, HTTP_STATUS_BAD_REQUEST, "Bad Request");
        } else if (strcmp(parsed.method, "GET") == 0 && parsed.content_length == 0) {
            CacheEntry *entry = cache_get_entry(&cache, url, parsed.headers);
            if (!entry)
                error_response(client, HTTP_STATUS_BAD_GATEWAY, "Bad Gateway");
            else if (cache_serve(client, entry) == CACHE_SERVE_FAILED)
                error_response(client, HTTP_STATUS_BAD_GATEWAY, "Bad Gateway");
            if (entry)
                cache_release(&cache, entry);
        } else {
            size_t body_size = used > body_offset ? used - body_offset : 0;
            
            if (body_size > parsed.content_length)
                body_size = parsed.content_length;
            ForwardResult result = FORWARD_COMPLETE;
            
            if (parsed.expect_continue && body_size < parsed.content_length) {
                static const char continue_response[] = HTTP_CONTINUE_RESPONSE;
                if (net_send_all(client, continue_response, sizeof(continue_response) - 1) < 0)
                    result = FORWARD_INTERRUPTED;
            }
            if (result == FORWARD_COMPLETE)
                result = forward_request(client, &parsed, url,
                                         request + body_offset, body_size);
            if (result == FORWARD_FAILED)
                error_response(client, HTTP_STATUS_BAD_GATEWAY, "Bad Gateway");
        }
    }
    free(url);
    if (close(client) < 0)
        perror("close client socket");
    return NULL;
}

