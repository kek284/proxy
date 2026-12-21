#define _POSIX_C_SOURCE 200809L

#include "request.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Разбираем обычный absolute-form URL, который клиент посылает прокси. */
int request_parse_url(const char *url, char **host, char **port, char **path)
{
    if (strncasecmp(url, "http://", 7) != 0)
        return -1;

    const char *begin = url + 7;
    const char *end = strpbrk(begin, "/?#");
    if (!end)
        end = begin + strlen(begin);
    if (end == begin || memchr(begin, '@', (size_t)(end - begin)))
        return -1;

    const char *host_begin = begin;
    const char *host_end = end;
    const char *port_begin = NULL;
    if (*begin == '[') {
        host_begin = begin + 1;
        host_end = memchr(host_begin, ']', (size_t)(end - host_begin));
        if (!host_end)
            return -1;
        if (host_end + 1 < end) {
            if (host_end[1] != ':')
                return -1;
            port_begin = host_end + 2;
        }
    } else {
        const char *colon = memchr(begin, ':', (size_t)(end - begin));
        if (colon) {
            if (memchr(colon + 1, ':', (size_t)(end - colon - 1)))
                return -1;
            host_end = colon;
            port_begin = colon + 1;
        }
    }
    if (host_end == host_begin || (port_begin && port_begin == end))
        return -1;

    *host = strndup(host_begin, (size_t)(host_end - host_begin));
    *port = port_begin ? strndup(port_begin, (size_t)(end - port_begin)) : strdup("80");
    if (!*host || !*port || !**port)
        return -1;

    const char *fragment = strchr(end, '#');
    size_t suffix_size = fragment ? (size_t)(fragment - end) : strlen(end);
    if (!suffix_size || *end == '#')
        *path = strdup("/");
    else if (*end == '/')
        *path = strndup(end, suffix_size);
    else if (*end == '?') {
        size_t query_size = suffix_size;
        *path = malloc(query_size + 2);
        if (*path) {
            (*path)[0] = '/';
            memcpy(*path + 1, end, query_size);
            (*path)[query_size + 1] = '\0';
        }
    } else
        *path = strdup("/");
    return *path ? 0 : -1;
}

/* Читаем одну HTTP-строку запроса и находим Host, не разбирая заголовки вслепую. */
int request_parse(char *text, Request *request)
{
    char *line_end = strstr(text, "\r\n");
    if (!line_end)
        return -1;
    *line_end = '\0';
    char extra;
    if (sscanf(text, "%15s %32767s %15s %c", request->method,
               request->target, request->version, &extra) != 3)
        return -1;
    if (strcmp(request->version, "HTTP/1.0") != 0 &&
        strcmp(request->version, "HTTP/1.1") != 0)
        return -1;

    request->host[0] = '\0';
    request->headers[0] = '\0';
    char *line = line_end + 2;
    while (*line && !(line[0] == '\r' && line[1] == '\n')) {
        line_end = strstr(line, "\r\n");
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
            if (!*value || strspn(value, "0") != strlen(value))
                return -1;
        } else if (strcasecmp(line, "Transfer-Encoding") == 0) {
            return -1;
            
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
            if (used + size + 2 >= sizeof(request->headers))
                return -1;
            memcpy(request->headers + used, line, size);
            memcpy(request->headers + used + size, "\r\n", 3);
        }
        line = line_end + 2;
    }
    return 0;
}

char *request_url(const Request *request)
{
    char *url;
    if (strncasecmp(request->target, "http://", 7) == 0) {
        url = strdup(request->target);
    } else {
        if (request->target[0] != '/' || !request->host[0])
            return NULL;
        size_t size = strlen(request->host) + strlen(request->target) + 8;
        url = malloc(size);
        if (url)
            snprintf(url, size, "http://%s%s", request->host, request->target);
    }
    if (!url)
        return NULL;

    char *host = NULL, *port = NULL, *path = NULL;
    if (request_parse_url(url, &host, &port, &path) < 0) {
        free(url);
        url = NULL;
    }
    free(host);
    free(port);
    free(path);
    return url;
}

