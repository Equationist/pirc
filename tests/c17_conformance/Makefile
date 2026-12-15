CC ?= cc
CFLAGS ?= -std=c99 -D_XOPEN_SOURCE=700 -Wall -Wextra -Werror -pthread -O2

all: run_c17

run_c17: run_c17.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f run_c17

.PHONY: all clean
