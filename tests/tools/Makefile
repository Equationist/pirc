CC ?= cc
CFLAGS ?= -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror

all: pir_run_timeout

pir_run_timeout: pir_run_timeout.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f pir_run_timeout

.PHONY: all clean
