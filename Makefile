CC      = gcc
CFLAGS  = -O2 -Wall -Wextra -Wpedantic -pthread -D_GNU_SOURCE
LDFLAGS = -pthread

all: server

server: server.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

asan: server.c
	$(CC) -g -O1 -fsanitize=address,undefined -Wall -Wextra -D_GNU_SOURCE -o server_asan $< -pthread

clean:
	rm -f server server_asan

.PHONY: all clean asan