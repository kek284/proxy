#ifndef PROXY_NET_H
#define PROXY_NET_H

#include <stddef.h>
#include <sys/types.h>

enum { INVALID_FILE_DESCRIPTOR = -1 };

int net_send_all(int fd, const void *data, size_t size);
int net_set_socket_timeout(int fd);
int net_connect_origin(const char *host, const char *port);

#endif
