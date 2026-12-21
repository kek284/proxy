CC ?= gcc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -pthread

all: proxy

SOURCES = proxy.c http/handler.c http/request.c cache/cache.c net/net.c
HEADERS = http/handler.h http/request.h cache/cache.h net/net.h

proxy: $(SOURCES) $(HEADERS)
	$(CC) $(CFLAGS) $(SOURCES) -o proxy

clean:
	rm -f proxy

.PHONY: all clean
