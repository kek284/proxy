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
#include <time.h>
#include <unistd.h>

enum { BUFFER_SIZE = 16384, REQUEST_SIZE = 32768, CACHE_SECONDS = 10 };

typedef struct CacheEntry {
    char *url;
    char *host;
    char *port;
    char *path;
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

    const char *colon = memchr(begin, ':', (size_t)(end - begin));
    size_t host_size = (size_t)((colon ? colon : end) - begin);
    if (!host_size)
        return -1;
    *host = strndup(begin, host_size);
    *port = colon ? strndup(colon + 1, (size_t)(end - colon - 1)) : strdup("80");
    
    if (!*host || !*port || !**port)
        return -1;

    if (*end == '/')
        *path = strdup(end);
    else if (*end == '?') {
        size_t query_size = strlen(end);
        *path = malloc(query_size + 2);
        if (*path) {
            (*path)[0] = '/';
            memcpy(*path + 1, end, query_size + 1);
        }
    } else
        *path = strdup("/");
    return *path ? 0 : -1;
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

    char request[REQUEST_SIZE];
    int length = snprintf(request, sizeof(request), "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", entry->path, entry->host);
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
        if (count <= 0)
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

static CacheEntry *get_entry(const char *url)
{
    pthread_mutex_lock(&cache_lock);
    time_t now = time(NULL);
    CacheEntry **link = &cache;
    while (*link) {
        CacheEntry *entry = *link;
        pthread_mutex_lock(&entry->lock);
        
        int expired = entry->finished && entry->expires && entry->expires <= now;
        pthread_mutex_unlock(&entry->lock);
        if (expired && entry->users == 0) {
            *link = entry->next;
            close(entry->file);
            pthread_mutex_destroy(&entry->lock);
            pthread_cond_destroy(&entry->changed);
            free(entry->url);
            free(entry->host);
            free(entry->port);
            free(entry->path);
            free(entry);
            continue;
        }
        if (strcmp(entry->url, url) == 0) {
            entry->users++;
            pthread_mutex_unlock(&cache_lock);
            return entry;
        }
        link = &entry->next;
    }

    CacheEntry *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        pthread_mutex_unlock(&cache_lock);
        return NULL;
    }
    
    entry->url = strdup(url);
    entry->file = -1;
    char filename[] = "/tmp/proxy-cache-XXXXXX";
    entry->file = mkstemp(filename);
    
    if (entry->file >= 0)
        unlink(filename);
    
    int valid = entry->url && entry->file >= 0 &&
                parse_url(url, &entry->host, &entry->port, &entry->path) == 0;
    if (!valid || pthread_mutex_init(&entry->lock, NULL) != 0) {
        if (entry->file >= 0)
            close(entry->file);
        free(entry->url);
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
        free(entry->url);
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
    while (used + 1 < sizeof(request)) {
        ssize_t count = recv(client, request + used, sizeof(request) - used - 1, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        used += (size_t)count;
        request[used] = '\0';
        if (strstr(request, "\r\n\r\n"))
            break;
    }
    request[used] = '\0';

    char method[16], url[REQUEST_SIZE];
    if (sscanf(request, "%15s %32767s", method, url) != 2 || strcmp(method, "GET") != 0) {
        error_response(client, 400, "Bad Request");
    } else {
        CacheEntry *entry = get_entry(url);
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
