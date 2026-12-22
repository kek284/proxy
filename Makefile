CC ?= gcc
CPPFLAGS ?=
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -pthread

all: proxy

SOURCES = src/proxy.c src/http/handler.c src/http/forward.c src/http/request.c \
	  src/cache/cache.c src/net/net.c
HEADERS = include/http/handler.h include/http/forward.h include/http/request.h \
	  include/cache/cache.h include/net/net.h

proxy: $(SOURCES) $(HEADERS)
	$(CC) $(CPPFLAGS) -Iinclude $(CFLAGS) $(SOURCES) -o proxy

clean:
	rm -f proxy

.PHONY: all clean
