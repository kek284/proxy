#define _POSIX_C_SOURCE 200809L

#include "net.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum { CONNECT_TIMEOUT_MS = 5000 };

int net_send_all(int fd, const void *data, size_t size)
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

int net_set_socket_timeout(int fd)
{
    struct timeval timeout = {.tv_sec = 15};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
        return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0)
        return -1;
    return 0;
}

static int time_left(struct timespec deadline)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;

    long seconds = deadline.tv_sec - now.tv_sec;
    long nanoseconds = deadline.tv_nsec - now.tv_nsec;
    long milliseconds = seconds * 1000 + (nanoseconds + 999999) / 1000000;
    if (milliseconds <= 0)
        return 0;
    return milliseconds > INT_MAX ? INT_MAX : (int)milliseconds;
}

/* connect() сам по себе блокируется, поэтому ждём готовность сокета через poll. */
static int connect_with_timeout(int fd, const struct sockaddr *address,
                                socklen_t address_size)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return -1;

    int connected = connect(fd, address, address_size) == 0;
    if (!connected && errno != EINPROGRESS && errno != EINTR)
        return -1;

    if (!connected) {
        struct timespec deadline;
        if (clock_gettime(CLOCK_MONOTONIC, &deadline) < 0)
            return -1;
        deadline.tv_sec += CONNECT_TIMEOUT_MS / 1000;
        deadline.tv_nsec += (CONNECT_TIMEOUT_MS % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }

        struct pollfd poll_fd = {.fd = fd, .events = POLLOUT};
        int ready;
        do {
            int timeout = time_left(deadline);
            if (timeout < 0)
                return -1;
            if (timeout == 0) {
                errno = ETIMEDOUT;
                return -1;
            }
            ready = poll(&poll_fd, 1, timeout);
        } while (ready < 0 && errno == EINTR);

        if (ready == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (ready < 0)
            return -1;

        int error = 0;
        socklen_t error_size = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &error_size) < 0)
            return -1;
        if (error) {
            errno = error;
            return -1;
        }
    }

    if (fcntl(fd, F_SETFL, flags) < 0)
        return -1;
    return 0;
}

int net_connect_origin(const char *host, const char *port)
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
        if (fd >= 0 && connect_with_timeout(fd, address->ai_addr,
                                            address->ai_addrlen) == 0)
            break;
        if (fd >= 0)
            close(fd);
        fd = -1;
    }
    freeaddrinfo(addresses);
    return fd;
}

