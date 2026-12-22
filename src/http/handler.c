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

static void error_response(int client, int code, const char *message)
{
    char response[256];
    int size = snprintf(response, sizeof(response), "HTTP/1.0 %d %s\r\nConnection: close\r\n\r\n%s\n", code, message, message);
    if (size > 0) net_send_all(client, response, (size_t)size);
}

void *handle_client(void *arg)
{
    ClientArgs *client_args = arg;
    int client = client_args->client;
    Cache *cache = client_args->cache;
    free(arg);
    char request[REQUEST_SIZE];
    size_t used = 0;
    int complete = 0;

    if (net_set_socket_timeout(client) < 0) {
        perror("client socket timeout");
        close(client);
        return NULL;
    }
    while (used + 1 < sizeof(request)) {
        ssize_t count = recv(client, request + used, sizeof(request) - used - 1, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        
        used += (size_t)count;
        request[used] = '\0';
        if (strstr(request, "\r\n\r\n")) {
            complete = 1;
            break;
        }
    }
    request[used] = '\0';
    char *header_end = strstr(request, "\r\n\r\n");
    size_t body_offset = header_end ? (size_t)(header_end + 4 - request) : used;

    Request parsed;
    char *url = NULL;

    if (!complete || request_parse(request, &parsed) < 0) {
        error_response(client, 400, "Bad Request");
    } else if (strcmp(parsed.method, "CONNECT") == 0) {
        error_response(client, 501, "Not Implemented");
    } else {
        url = request_url(&parsed);
        
        if (!url) {
            error_response(client, 400, "Bad Request");
        } else if (strcmp(parsed.method, "GET") == 0 && parsed.content_length == 0) {
            CacheEntry *entry = cache_get_entry(cache, url, parsed.headers);
            if (!entry)
                error_response(client, 502, "Bad Gateway");
            else if (cache_serve(client, entry) < 0)
                error_response(client, 502, "Bad Gateway");
            if (entry)
                cache_release(cache, entry);
        } else {
            size_t body_size = used > body_offset ? used - body_offset : 0;
            
            if (body_size > parsed.content_length)
                body_size = parsed.content_length;
            int result = 1;
            
            if (parsed.expect_continue && body_size < parsed.content_length) {
                static const char continue_response[] = "HTTP/1.1 100 Continue\r\n\r\n";
                if (net_send_all(client, continue_response, sizeof(continue_response) - 1) < 0)
                    result = 0;
            }
            if (result > 0)
                result = forward_request(client, &parsed, url,
                                         request + body_offset, body_size);
            if (result < 0)
                error_response(client, 502, "Bad Gateway");
        }
    }
    free(url);
    close(client);
    return NULL;
}

