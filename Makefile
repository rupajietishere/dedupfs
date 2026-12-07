CC = gcc
CFLAGS = -Wall -Wextra -g -O0 -D_FILE_OFFSET_BITS=64 $(shell pkg-config --cflags fuse3) -Iinclude
LDFLAGS = $(shell pkg-config --libs fuse3) -lcrypto -lz -llz4 -lpthread
SAN_FLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer

SRCS = src/main.c src/fuse_ops.c src/chunker.c src/store.c src/meta.c
HDRS = include/dedupfs.h

all: dedupfs

dedupfs: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) $(SAN_FLAGS) $(SRCS) -o dedupfs $(LDFLAGS)

gdb_build: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) $(SRCS) -o dedupfs_gdb $(LDFLAGS)

clean:
	rm -f dedupfs dedupfs_gdb backing/*.bin backing/*.meta backing/*.tmp backing/*.bak
