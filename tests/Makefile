CC ?= gcc
CFLAGS = -Wall -Wextra -pthread -O2
INCLUDES = -I../user_space -I../kernel_space

TARGETS = user_test stress_test kernel_test

all: $(TARGETS)

user_test: user_tests.c ../user_space/queue.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

stress_test: stress_test.c ../user_space/queue.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

kernel_test: kernel_tests.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $<

# AddressSanitizer + UndefinedBehaviorSanitizer build for leak & memory error detection
asan: CFLAGS += -fsanitize=address,undefined -g -fno-omit-frame-pointer
asan: clean $(TARGETS)

# ThreadSanitizer build for race condition analysis
tsan: CFLAGS += -fsanitize=thread -g
tsan: clean $(TARGETS)

test: user_test stress_test
	@echo "--- Running Unit Tests ---"
	./user_test
	@echo "\n--- Running 1,000-Task Automated Stress Test ---"
	./stress_test

valgrind: user_test stress_test
	valgrind --leak-check=full --show-leak-kinds=all --error-exitcode=1 ./user_test
	valgrind --leak-check=full --show-leak-kinds=all --error-exitcode=1 ./stress_test

clean:
	rm -f $(TARGETS) *.o

.PHONY: all clean test asan tsan valgrind
