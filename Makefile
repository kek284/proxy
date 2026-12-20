CC = gcc
CFLAGS = -std=c11 -O2 -Wall -Wextra -Wpedantic -pthread

all: proxy

proxy: proxy.c
	$(CC) $(CFLAGS) proxy.c -o proxy

clean:
	rm -f proxy

.PHONY: all clean
