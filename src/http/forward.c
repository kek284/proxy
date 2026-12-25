#define _POSIX_C_SOURCE 200809L

#include "http/forward.h"

#include "net/net.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "http/request.h"

enum { FORWARD_BUFFER_SIZE = 16384 };

ForwardResult forward_request(int client, const Request *request, const char *url,
                              const char *body, size_t body_size)
{
    char parts_storage[URL_PARTS_STORAGE_SIZE];
    UrlParts parts;
    if (request_parse_url(url, parts_storage, sizeof(parts_storage), &parts) < 0) {
        return FORWARD_FAILED;
    }

    int origin = net_connect_origin(parts.host, parts.port);
    if (origin == INVALID_FILE_DESCRIPTOR)
        return FORWARD_FAILED;
    ForwardResult result = FORWARD_FAILED;
    char *buffer = NULL;
    if (net_set_socket_timeout(origin) < 0)
        goto finish;

    char authority[REQUEST_SIZE];
    int authority_size = request_format_authority(authority, sizeof(authority), &parts);
    if (authority_size < 0 || (size_t)authority_size >= sizeof(authority))
        goto finish;

    char outgoing[REQUEST_SIZE];
    int outgoing_size = snprintf(outgoing, sizeof(outgoing),
                                 "%s %s " HTTP_VERSION_10 HTTP_CRLF "Host: %s" HTTP_CRLF
                                 "Connection: close" HTTP_CRLF "%s" HTTP_CRLF,
                                 request->method, parts.path, authority,
                                 request->headers);

    if (outgoing_size < 0 || (size_t)outgoing_size >= sizeof(outgoing) ||
        net_send_all(origin, outgoing, (size_t)outgoing_size) < 0)
        goto finish;

    size_t sent_body = body_size;
    if (sent_body > request->content_length)
        sent_body = request->content_length;
    if (sent_body && net_send_all(origin, body, sent_body) < 0)
        goto finish;

    buffer = malloc(FORWARD_BUFFER_SIZE);
    if (!buffer)
        goto finish;
    while (sent_body < request->content_length) {
        
        size_t remaining = request->content_length - sent_body;
        size_t amount = remaining < FORWARD_BUFFER_SIZE ? remaining : FORWARD_BUFFER_SIZE;
        ssize_t count = recv(client, buffer, amount, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            result = FORWARD_INTERRUPTED;
            goto finish;
        }
        if (net_send_all(origin, buffer, (size_t)count) < 0)
            goto finish;
        sent_body += (size_t)count;
    }

    size_t response_size = 0;
    for (;;) {
        ssize_t count = recv(origin, buffer, FORWARD_BUFFER_SIZE, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0) {
            result = response_size ? FORWARD_INTERRUPTED : FORWARD_FAILED;
            goto finish;
        }
        if (count == 0) {
            result = FORWARD_COMPLETE;
            goto finish;
        }
        if (net_send_all(client, buffer, (size_t)count) < 0) {
            result = FORWARD_INTERRUPTED;
            goto finish;
        }
        response_size += (size_t)count;
    }

finish:
    free(buffer);
    if (close(origin) < 0)
        perror("close origin socket");
    return result;
}
