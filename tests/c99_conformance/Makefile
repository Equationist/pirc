CC ?= cc
CFLAGS ?= -std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -pthread -O2

all: run_c99

run_c99: run_c99.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f run_c99

.PHONY: all clean
