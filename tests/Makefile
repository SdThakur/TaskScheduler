CC = gcc
CFLAGS = -Wall -Wextra -pthread
KERNEL_TEST_LIBS = -lpthread

all: user_test kernel_test

user_test: user_tests.c ../user_space/queue.c
	$(CC) $(CFLAGS) -I../user_space -o $@ $^ $(KERNEL_TEST_LIBS)

kernel_test: kernel_tests.c
	$(CC) $(CFLAGS) -o $@ $< $(KERNEL_TEST_LIBS)

clean:
	rm -f user_test kernel_test

.PHONY: all clean
