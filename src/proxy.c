#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cache/cache.h"
#include "http/handler.h"
#include "http/request.h"
#include "net/net.h"

enum {
    ARGUMENT_COUNT_WITH_PORT = 2,
    LISTEN_BACKLOG = 128,
    SYSTEM_CALL_SUCCESS = 0,
    SOCKET_OPTION_ENABLED = 1,
    SOCKET_OPTION_DISABLED = 0
};

/* После ошибки detach пытаемся join-нуть поток, чтобы не потерять его ресурсы. */
static void detach_thread(pthread_t thread)
{
    int error = pthread_detach(thread);
    if (!error)
        return;

    fprintf(stderr, "pthread_detach: %s\n", strerror(error));
    error = pthread_join(thread, NULL);
    if (error)
        fprintf(stderr, "pthread_join after detach failure: %s\n", strerror(error));
}

int main(int argc, char **argv)
{
    if (argc > ARGUMENT_COUNT_WITH_PORT) {
        fprintf(stderr, "Usage: %s [port]\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("signal");
        return EXIT_FAILURE;
    }

    const char *port = argc == ARGUMENT_COUNT_WITH_PORT ? argv[1] : HTTP_DEFAULT_PORT;
    struct addrinfo hints = {0};
    struct addrinfo *addresses;
    hints.ai_family = AF_INET6;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    int resolve_error = getaddrinfo(NULL, port, &hints, &addresses);
    if (resolve_error != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(resolve_error));
        return EXIT_FAILURE;
    }

    int server_fd = INVALID_FILE_DESCRIPTOR;
    for (struct addrinfo *address = addresses; address; address = address->ai_next) {
        server_fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (server_fd == INVALID_FILE_DESCRIPTOR)
            continue;
        int yes = SOCKET_OPTION_ENABLED;
        int no = SOCKET_OPTION_DISABLED;

        if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0 ||
            setsockopt(server_fd, IPPROTO_IPV6, IPV6_V6ONLY, &no, sizeof(no)) < 0) {
            perror("setsockopt");
            if (close(server_fd) < 0)
                perror("close server socket");
            server_fd = INVALID_FILE_DESCRIPTOR;
            continue;
        }

        if (bind(server_fd, address->ai_addr, address->ai_addrlen) == SYSTEM_CALL_SUCCESS &&
            listen(server_fd, LISTEN_BACKLOG) == SYSTEM_CALL_SUCCESS)
            break;
        if (close(server_fd) < 0)
            perror("close server socket");
        server_fd = INVALID_FILE_DESCRIPTOR;
    }
    freeaddrinfo(addresses);
    if (server_fd == INVALID_FILE_DESCRIPTOR) {
        perror("bind/listen");
        return EXIT_FAILURE;
    }

    Cache cache;
    int error = cache_init(&cache);
    if (error) {
        fprintf(stderr, "cache_init: %s\n", strerror(error));
        if (close(server_fd) < 0)
            perror("close server socket");
        return EXIT_FAILURE;
    }

    printf("Proxy listens on port %s\n", port);
    for (;;) {
        int client = accept(server_fd, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            continue;
        }
        ClientArgs *argument = malloc(sizeof(*argument));
        if (!argument) {
            if (close(client) < 0)
                perror("close client socket");
            continue;
        }
        argument->client = client;
        argument->cache = cache;
        pthread_t thread;
        int error = pthread_create(&thread, NULL, handle_client, argument);
        if (error) {
            fprintf(stderr, "pthread_create: %s\n", strerror(error));
            if (close(client) < 0)
                perror("close client socket");
            free(argument);
        } else {
            detach_thread(thread);
        }
    }
}
