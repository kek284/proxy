#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum { BUFFER_SIZE = 16384, REQUEST_SIZE = 32768, CACHE_SECONDS = 10 };

typedef struct {
    char method[16];
    char target[REQUEST_SIZE];
    char host[REQUEST_SIZE];
    char version[16];
    char headers[REQUEST_SIZE];
} Request;

typedef struct CacheEntry {
    char *key;
    char *host;
    char *port;
    char *path;
    char *headers;
    int file;
    size_t ready;
    int finished;
    int failed;
    size_t users;
    time_t expires;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    struct CacheEntry *next;
} CacheEntry;

static CacheEntry *cache;
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

static int send_all(int fd, const void *data, size_t size)
{
    const char *bytes = data;
    while (size) {
        ssize_t sent = send(fd, bytes, size, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0)
            return -1;
        bytes += sent;
        size -= (size_t)sent;
    }
    return 0;
}

static void error_response(int client, int code, const char *message)
{
    char response[256];
    int size = snprintf(response, sizeof(response), "HTTP/1.0 %d %s\r\nConnection: close\r\n\r\n%s\n", code, message, message);
    if (size > 0) send_all(client, response, (size_t)size);
}

/* Разбираем обычный absolute-form URL, который клиент посылает прокси. */
static int parse_url(const char *url, char **host, char **port, char **path)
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
static int parse_request(char *text, Request *request)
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

static char *request_url(const Request *request)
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
    if (parse_url(url, &host, &port, &path) < 0) {
        free(url);
        url = NULL;
    }
    free(host);
    free(port);
    free(path);
    return url;
}

static void set_socket_timeout(int fd)
{
    struct timeval timeout = {.tv_sec = 15};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

static int connect_origin(const char *host, const char *port)
{
    struct addrinfo hints = {0};
    struct addrinfo *addresses;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host, port, &hints, &addresses) != 0)
        return -1;

    int fd = -1;
    for (struct addrinfo *address = addresses; address; address = address->ai_next) {
        
        fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (fd >= 0 && connect(fd, address->ai_addr, address->ai_addrlen) == 0)
            break;
        if (fd >= 0)
            close(fd);
        fd = -1;
    }
    freeaddrinfo(addresses);
    return fd;
}

/* Один загрузчик пишет в файл, затем сообщает клиентам, сколько байтов готово. */
static void *download(void *arg)
{
    CacheEntry *entry = arg;
    int origin = connect_origin(entry->host, entry->port);
    if (origin < 0)
        goto failed;
    set_socket_timeout(origin);

    char request[REQUEST_SIZE];
    char authority[REQUEST_SIZE];
    int authority_size;
    if (strchr(entry->host, ':')) {
        authority_size = strcmp(entry->port, "80") == 0
            ? snprintf(authority, sizeof(authority), "[%s]", entry->host)
            : snprintf(authority, sizeof(authority), "[%s]:%s", entry->host, entry->port);
    } else {
        authority_size = strcmp(entry->port, "80") == 0
            ? snprintf(authority, sizeof(authority), "%s", entry->host)
            : snprintf(authority, sizeof(authority), "%s:%s", entry->host, entry->port);
    }
    int length = authority_size < 0 || (size_t)authority_size >= sizeof(authority)
        ? -1
        : snprintf(request, sizeof(request),
                   "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n%s\r\n",
                   entry->path, authority, entry->headers);
    if (length < 0 || (size_t)length >= sizeof(request) ||
        send_all(origin, request, (size_t)length) < 0) {
        close(origin);
        goto failed;
    }

    char buffer[BUFFER_SIZE];
    size_t offset = 0;

    while(1) {
        ssize_t count = recv(origin, buffer, sizeof(buffer), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0) {
            close(origin);
            goto failed;
        }
        if (count == 0)
            break;

        size_t written = 0;
        while (written < (size_t)count) {
            ssize_t result = pwrite(entry->file, buffer + written, (size_t)count - written, (off_t)(offset + written));
            if (result < 0 && errno == EINTR)
                continue;
            if (result <= 0) {
                close(origin);
                goto failed;
            }
            written += (size_t)result;
        }
        offset += (size_t)count;
        pthread_mutex_lock(&entry->lock);
        entry->ready = offset;
        pthread_cond_broadcast(&entry->changed);
        pthread_mutex_unlock(&entry->lock);
    }
    close(origin);
    if (offset == 0)
        goto failed;

    pthread_mutex_lock(&entry->lock);
    entry->finished = 1;
    entry->expires = time(NULL) + CACHE_SECONDS;
    pthread_cond_broadcast(&entry->changed);
    pthread_mutex_unlock(&entry->lock);
    return NULL;

failed:
    pthread_mutex_lock(&entry->lock);
    entry->failed = 1;
    entry->finished = 1;
    pthread_cond_broadcast(&entry->changed);
    pthread_mutex_unlock(&entry->lock);
    return NULL;
}

static CacheEntry *get_entry(const char *url, const char *headers)
{
    size_t key_size = strlen(url) + strlen(headers) + 2;
    char *key = malloc(key_size);
    if (!key)
        return NULL;
    snprintf(key, key_size, "%s\n%s", url, headers);

    pthread_mutex_lock(&cache_lock);
    time_t now = time(NULL);
    CacheEntry **link = &cache;
    while (*link) {
        CacheEntry *entry = *link;
        pthread_mutex_lock(&entry->lock);
        
        int expired = entry->finished &&
                      (entry->failed || (entry->expires && entry->expires <= now));
        pthread_mutex_unlock(&entry->lock);
        if (expired && entry->users == 0) {
            *link = entry->next;
            close(entry->file);
            pthread_mutex_destroy(&entry->lock);
            pthread_cond_destroy(&entry->changed);
            free(entry->host);
            free(entry->port);
            free(entry->path);
            free(entry->headers);
            free(entry->key);
            free(entry);
            continue;
        }
        if (!expired && strcmp(entry->key, key) == 0) {
            entry->users++;
            pthread_mutex_unlock(&cache_lock);
            free(key);
            return entry;
        }
        link = &entry->next;
    }

    CacheEntry *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        pthread_mutex_unlock(&cache_lock);
        free(key);
        return NULL;
    }
    entry->key = key;
    entry->headers = strdup(headers);
    entry->file = -1;
    char filename[] = "/tmp/proxy-cache-XXXXXX";
    entry->file = mkstemp(filename);
    
    if (entry->file >= 0)
        unlink(filename);
    
    int valid = entry->headers && entry->file >= 0 &&
                parse_url(url, &entry->host, &entry->port, &entry->path) == 0;
    if (!valid || pthread_mutex_init(&entry->lock, NULL) != 0) {
        if (entry->file >= 0)
            close(entry->file);
        free(entry->key);
        free(entry->headers);
        free(entry->host);
        free(entry->port);
        free(entry->path);
        free(entry);
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }
    if (pthread_cond_init(&entry->changed, NULL) != 0) {
        pthread_mutex_destroy(&entry->lock);
        close(entry->file);
        free(entry->key);
        free(entry->headers);
        free(entry->host);
        free(entry->port);
        free(entry->path);
        free(entry);
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }
    entry->next = cache;
    entry->users = 1;
    cache = entry;

    pthread_t thread;
    int error = pthread_create(&thread, NULL, download, entry);
    if (error) {
        entry->failed = entry->finished = 1;
    } else {
        pthread_detach(thread);
    }
    pthread_mutex_unlock(&cache_lock);
    return entry;
}

static void serve_entry(int client, CacheEntry *entry)
{
    size_t offset = 0;
    char buffer[BUFFER_SIZE];
    while (1) {
        pthread_mutex_lock(&entry->lock);
        while (offset == entry->ready && !entry->finished)
            pthread_cond_wait(&entry->changed, &entry->lock);
        
        size_t available = entry->ready - offset;
        int failed = entry->failed;
        int finished = entry->finished;
        pthread_mutex_unlock(&entry->lock);

        if (available) {
            size_t amount = available < sizeof(buffer) ? available : sizeof(buffer);
            ssize_t count = pread(entry->file, buffer, amount, (off_t)offset);
            
            if (count <= 0 || send_all(client, buffer, (size_t)count) < 0)
                return;
            offset += (size_t)count;
        } else if (finished) {
            if (failed && offset == 0)
                error_response(client, 502, "Bad Gateway");
            return;
        }
    }
}

static void *handle_client(void *arg)
{
    int client = *(int *)arg;
    free(arg);
    char request[REQUEST_SIZE];
    size_t used = 0;
    int complete = 0;
    set_socket_timeout(client);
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

    Request parsed;
    char *url = NULL;
    if (!complete || parse_request(request, &parsed) < 0) {
        error_response(client, 400, "Bad Request");
    } else if (strcmp(parsed.method, "GET") != 0) {
        error_response(client, 501, "Not Implemented");
    } else {
        url = request_url(&parsed);
        if (!url) {
            error_response(client, 400, "Bad Request");
        } else {
            CacheEntry *entry = get_entry(url, parsed.headers);
            if (!entry)
                error_response(client, 502, "Bad Gateway");
            else
                serve_entry(client, entry);
            if (entry) {
                pthread_mutex_lock(&cache_lock);
                entry->users--;
                pthread_mutex_unlock(&cache_lock);
            }
        }
    }
    free(url);
    close(client);
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc > 2) {
        fprintf(stderr, "Usage: %s [port]\n", argv[0]);
        return EXIT_FAILURE;
    }
    signal(SIGPIPE, SIG_IGN);

    const char *port = argc == 2 ? argv[1] : "80";
    struct addrinfo hints = {0};
    struct addrinfo *addresses;
    hints.ai_family = AF_INET6;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    if (getaddrinfo(NULL, port, &hints, &addresses) != 0) {
        fprintf(stderr, "Cannot resolve listen address\n");
        return EXIT_FAILURE;
    }

    int server = -1;
    for (struct addrinfo *address = addresses; address; address = address->ai_next) {
        server = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (server < 0)
            continue;
        int yes = 1, no = 0;

        setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        setsockopt(server, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no));
        
        if (bind(server, address->ai_addr, address->ai_addrlen) == 0 && listen(server, 128) == 0)
            break;
        close(server);
        server = -1;
    }
    freeaddrinfo(addresses);
    if (server < 0) {
        perror("bind/listen");
        return EXIT_FAILURE;
    }
    printf("Proxy listens on port %s\n", port);
    while(1) {
        int client = accept(server, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            continue;
        }
        int *argument = malloc(sizeof(*argument));
        if (!argument) {
            close(client);
            continue;
        }
        *argument = client;
        pthread_t thread;
        if (pthread_create(&thread, NULL, handle_client, argument) != 0) {
            close(client);
            free(argument);
        } else
            pthread_detach(thread);
    }
}
