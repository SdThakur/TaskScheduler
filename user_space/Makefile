CC=gcc
CFLAGS=-pthread -Wall

all: scheduler

scheduler: main.c queue.c
	$(CC) $(CFLAGS) -o scheduler main.c queue.c
