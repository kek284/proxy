#define _POSIX_C_SOURCE 200809L

#include "http/request.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define STRINGIFY_INNER(value) #value
#define STRINGIFY(value) STRINGIFY_INNER(value)

/* Разбираем обычный absolute-form URL, который клиент посылает прокси. */
int request_parse_url(const char *url, char *storage, size_t storage_size,
                      UrlParts *parts)
{
    if (strncasecmp(url, HTTP_SCHEME, HTTP_SCHEME_LENGTH) != 0)
        return -1;

    const char *begin = url + HTTP_SCHEME_LENGTH;
    const char *end = strpbrk(begin, "/?#");
    if (!end)
        end = begin + strlen(begin);
    if (end == begin || memchr(begin, '@', (size_t)(end - begin)))
        return -1;

    const char *host_begin = begin;
    const char *host_end = end;
    const char *port_begin = NULL;
    
    if (*begin == '[') {
        host_begin = begin + sizeof(char);
        host_end = memchr(host_begin, ']', (size_t)(end - host_begin));
        if (!host_end)
            return -1;
        const char *after_host = host_end + sizeof(char);
        if (after_host < end) {
            if (*after_host != ':')
                return -1;
            port_begin = after_host + sizeof(char);
        }
    } else {
        const char *colon = memchr(begin, ':', (size_t)(end - begin));
        if (colon) {
            if (memchr(colon + 1, ':', (size_t)(end - colon - 1)))
                return -1;
            host_end = colon;
            port_begin = colon + sizeof(char);
        }
    }
    if (host_end == host_begin || (port_begin && port_begin == end))
        return -1;

    const char *fragment = strchr(end, '#');
    size_t suffix_size = fragment ? (size_t)(fragment - end) : strlen(end);
    
    size_t host_size = (size_t)(host_end - host_begin);
    size_t port_size = port_begin ? (size_t)(end - port_begin) :
                       sizeof(HTTP_DEFAULT_PORT) - sizeof(char);
    size_t path_size = suffix_size ? suffix_size :
                       sizeof(HTTP_ROOT_PATH) - sizeof(char);
    
    bool add_slash = suffix_size && *end == '?';
    if (add_slash)
        path_size++;

    size_t needed = host_size + sizeof(char) + port_size + sizeof(char) +
                    path_size + sizeof(char);
    if (needed > storage_size)
        return -1;

    char *position = storage;
    parts->host = position;
    memcpy(position, host_begin, host_size);
    position[host_size] = '\0';
    position += host_size + sizeof(char);

    parts->port = position;
    if (port_begin) {
        memcpy(position, port_begin, port_size);
        position[port_size] = '\0';
    } else {
        memcpy(position, HTTP_DEFAULT_PORT, sizeof(HTTP_DEFAULT_PORT));
    }
    position += port_size + sizeof(char);

    parts->path = position;
    if (!suffix_size || *end == '#') {
        memcpy(position, HTTP_ROOT_PATH, sizeof(HTTP_ROOT_PATH));
    } else if (add_slash) {
        *position = '/';
        memcpy(position + sizeof(char), end, suffix_size);
        position[path_size] = '\0';
    } else {
        memcpy(position, end, suffix_size);
        position[suffix_size] = '\0';
    }
    return 0;
}

int request_format_authority(char *buffer, size_t size, const UrlParts *parts)
{
    if (strchr(parts->host, ':')) {
        if (strcmp(parts->port, HTTP_DEFAULT_PORT) == 0)
            return snprintf(buffer, size, "[%s]", parts->host);
        return snprintf(buffer, size, "[%s]:%s", parts->host, parts->port);
    }
    if (strcmp(parts->port, HTTP_DEFAULT_PORT) == 0)
        return snprintf(buffer, size, "%s", parts->host);
    return snprintf(buffer, size, "%s:%s", parts->host, parts->port);
}

/* Читаем одну HTTP-строку запроса и находим Host, не разбирая заголовки вслепую. */
int request_parse(char *text, Request *request)
{
    char *line_end = strstr(text, HTTP_CRLF);
    if (!line_end)
        return -1;
    *line_end = '\0';
    char extra;
    if (sscanf(text,
               "%" STRINGIFY(HTTP_METHOD_MAX_LENGTH) "s %"
               STRINGIFY(HTTP_TARGET_MAX_LENGTH) "s %"
               STRINGIFY(HTTP_VERSION_MAX_LENGTH) "s %c",
               request->method, request->target, request->version, &extra) !=
        REQUEST_LINE_FIELD_COUNT)
        return -1;
    if (strcmp(request->version, HTTP_VERSION_10) != 0 &&
        strcmp(request->version, HTTP_VERSION_11) != 0)
        return -1;

    request->host[0] = '\0';
    request->headers[0] = '\0';
    request->content_length = 0;
    request->has_content_length = false;
    request->expect_continue = false;
    
    char *line = line_end + HTTP_CRLF_LENGTH;
    while (*line && strncmp(line, HTTP_CRLF, HTTP_CRLF_LENGTH) != 0) {
        line_end = strstr(line, HTTP_CRLF);
        if (!line_end)
            return -1;
        
        *line_end = '\0';
        char *colon = strchr(line, ':');
        
        if (!colon || colon == line)
            return -1;
        *colon = '\0';
        char *value = colon + 1;
        
        while (*value == ' ' || *value == '\t')
            value++;
        
        if (strcasecmp(line, "Host") == 0) {
            size_t size = strlen(value);
            
            while (size && (value[size - 1] == ' ' || value[size - 1] == '\t'))
                value[--size] = '\0';
            if (!size || size >= sizeof(request->host) || request->host[0])
                return -1;
            memcpy(request->host, value, size + 1);
        } else if (strcasecmp(line, "Content-Length") == 0) {
            if (!*value || request->has_content_length)
                return -1;
            
            size_t length = 0;
            
            for (const char *digit = value; *digit; digit++) {
                if (*digit < '0' || *digit > '9')
                    return -1;
                size_t number = (size_t)(*digit - '0');
                if (length > (SIZE_MAX - number) / DECIMAL_BASE)
                    return -1;
                length = length * DECIMAL_BASE + number;
            }
            
            request->content_length = length;
            request->has_content_length = true;
            *colon = ':';

            size_t used = strlen(request->headers);
            size_t size = strlen(line);
            
            if (used + size + sizeof(HTTP_CRLF) > sizeof(request->headers))
                return -1;
            
            memcpy(request->headers + used, line, size);
            memcpy(request->headers + used + size, HTTP_CRLF, sizeof(HTTP_CRLF));
        } else if (strcasecmp(line, "Transfer-Encoding") == 0) {
            return -1;
        } else if (strcasecmp(line, "Expect") == 0) {
            size_t size = strlen(value);
            while (size && (value[size - 1] == ' ' || value[size - 1] == '\t'))
                value[--size] = '\0';
            if (strcasecmp(value, HTTP_EXPECT_CONTINUE) != 0 || request->expect_continue)
                return -1;
            request->expect_continue = true;
        } else if (strcasecmp(line, "Connection") != 0 &&
                   strcasecmp(line, "Proxy-Connection") != 0 &&
                   strcasecmp(line, "Proxy-Authorization") != 0 &&
                   strcasecmp(line, "Keep-Alive") != 0 &&
                   strcasecmp(line, "TE") != 0 &&
                   strcasecmp(line, "Trailer") != 0 &&
                   strcasecmp(line, "Upgrade") != 0) {
            *colon = ':';
            size_t used = strlen(request->headers);
            size_t size = strlen(line);
            if (used + size + sizeof(HTTP_CRLF) > sizeof(request->headers))
                return -1;
            memcpy(request->headers + used, line, size);
            memcpy(request->headers + used + size, HTTP_CRLF, sizeof(HTTP_CRLF));
        }
        line = line_end + HTTP_CRLF_LENGTH;
    }
    return 0;
}

char *request_url(const Request *request)
{
    char *url;
    if (strncasecmp(request->target, HTTP_SCHEME, HTTP_SCHEME_LENGTH) == 0) {
        url = strdup(request->target);
    } else {
        if (request->target[0] != '/' || !request->host[0])
            return NULL;
        size_t size = strlen(request->host) + strlen(request->target) + sizeof(HTTP_SCHEME);
        url = malloc(size);
        if (url) {
            int written = snprintf(url, size, HTTP_SCHEME "%s%s",
                                   request->host, request->target);
            if (written < 0 || (size_t)written >= size) {
                free(url);
                return NULL;
            }
        }
    }
    if (!url)
        return NULL;

    char storage[URL_PARTS_STORAGE_SIZE];
    UrlParts parts;
    if (request_parse_url(url, storage, sizeof(storage), &parts) < 0) {
        free(url);
        url = NULL;
    }
    return url;
}

