CC = gcc
CFLAGS = -Wall -Wextra -pthread

all: user_test kernel_test

# user_test links against the user-space queue library
user_test: user_tests.c ../user_space/queue.c
	$(CC) $(CFLAGS) -I../user_space -o $@ $^

# kernel_test uses ioctl via /dev/kscheduler.
# -I../kernel_space gives access to kqueue_ioctl.h (the shared ioctl interface).
kernel_test: kernel_tests.c
	$(CC) $(CFLAGS) -I../kernel_space -o $@ $<

clean:
	rm -f user_test kernel_test

.PHONY: all clean

