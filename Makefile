CC ?= gcc
PKG_CONFIG ?= pkg-config
CPPFLAGS ?=
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -pthread
GLIB_CFLAGS := $(shell $(PKG_CONFIG) --cflags glib-2.0)
GLIB_LIBS := $(shell $(PKG_CONFIG) --libs glib-2.0)

all: proxy

SOURCES = src/proxy.c src/http/handler.c src/http/forward.c src/http/request.c \
	  src/cache/cache.c src/container/hash_map.c src/net/net.c
HEADERS = include/http/handler.h include/http/forward.h include/http/request.h \
	  include/cache/cache.h include/container/hash_map.h include/net/net.h

proxy: $(SOURCES) $(HEADERS)
	$(CC) $(CPPFLAGS) $(GLIB_CFLAGS) -Iinclude $(CFLAGS) $(SOURCES) $(GLIB_LIBS) -o proxy

clean:
	rm -f proxy

.PHONY: all clean
