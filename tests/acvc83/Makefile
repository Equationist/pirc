CC ?= cc
CFLAGS ?= -std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -pthread -O2

all: run_acvc83

run_acvc83: run_acvc83.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f run_acvc83

.PHONY: all clean
