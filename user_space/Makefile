CC ?= gcc
CFLAGS = -pthread -Wall -Wextra -O2

all: scheduler

scheduler: main.c queue.c
	$(CC) $(CFLAGS) -o scheduler main.c queue.c

asan: CFLAGS += -fsanitize=address,undefined -g -fno-omit-frame-pointer
asan: clean scheduler

clean:
	rm -f scheduler *.o

.PHONY: all clean asan
