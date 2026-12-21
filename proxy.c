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

    Cache cache;
    int error = cache_init(&cache);
    if (error) {
        fprintf(stderr, "cache_init: %s\n", strerror(error));
        close(server);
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
        ClientArgs *argument = malloc(sizeof(*argument));
        if (!argument) {
            close(client);
            continue;
        }
        argument->client = client;
        argument->cache = &cache;
        pthread_t thread;
        if (pthread_create(&thread, NULL, handle_client, argument) != 0) {
            close(client);
            free(argument);
        } else
            pthread_detach(thread);
    }
}
