/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Portable strict-C99 runtime for `hare-pir`.
 *
 * Implements Hare's compiler-required `rt.*` primitives matching upstream
 * harec's ABI and memory layouts (`str` / `slice` = { data, length, capacity }).
 */

#include "../../../runtime/pir_os.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define HARE_STR2(x) #x
#define HARE_STR(x) HARE_STR2(x)
#ifndef __USER_LABEL_PREFIX__
#define __USER_LABEL_PREFIX__
#endif
#define HARE_SYM(name) __asm__(HARE_STR(__USER_LABEL_PREFIX__) name)

struct hare_str {
	const uint8_t *data;
	size_t length;
	size_t capacity;
};

struct hare_slice {
	void *data;
	size_t length;
	size_t capacity;
};

void hare_rt_abort(const struct hare_str *path, uint64_t line, uint64_t col,
                   struct hare_str msg) HARE_SYM("rt.abort");
void hare_rt_abort_fixed(const struct hare_str *path, uint64_t line, uint64_t col,
                         uint64_t reason) HARE_SYM("rt.abort_fixed");
uint8_t hare_rt_ensure(struct hare_slice *s, size_t membsz) HARE_SYM("rt.ensure");
void hare_rt_unensure(struct hare_slice *s, size_t membsz) HARE_SYM("rt.unensure");
void *hare_rt_malloc(size_t n) HARE_SYM("rt.malloc");
void hare_rt_free(void *p) HARE_SYM("rt.free");
void hare_rt_memcpy(void *dst, const void *src, size_t n) HARE_SYM("rt.memcpy");
void hare_rt_memmove(void *dst, const void *src, size_t n) HARE_SYM("rt.memmove");
void hare_rt_memset(void *dst, uint8_t val, size_t n) HARE_SYM("rt.memset");
uint8_t hare_rt_strcmp(struct hare_str a, struct hare_str b) HARE_SYM("rt.strcmp");

static const char *const fixed_reasons[6] = {
	"slice or array access out of bounds",
	"type assertion failed",
	"unreachable code",
	"slice allocation capacity smaller than initializer",
	"assertion failed",
	"error occurred",
};

static void
hare_write_stderr(const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		int64_t n = __pir_os_fd_write(PIR_FD_STDERR, buf + off, (int64_t)(len - off));
		if (n <= 0) {
			break;
		}
		off += (size_t)n;
	}
}

void
hare_rt_abort(const struct hare_str *path, uint64_t line, uint64_t col,
              struct hare_str msg)
{
	const char *pstr = (path && path->data) ? (const char *)path->data : "<unknown>";
	int plen = (path && path->data) ? (int)path->length : 9;
	const char *mstr = msg.data ? (const char *)msg.data : "";
	int mlen = msg.data ? (int)msg.length : 0;
	char buf[1024];
	int n = snprintf(buf, sizeof(buf), "Abort: %.*s:%llu:%llu: %.*s\n",
		plen, pstr,
		(unsigned long long)line,
		(unsigned long long)col,
		mlen, mstr);
	if (n > 0) {
		size_t len = ((size_t)n < sizeof(buf)) ? (size_t)n : (sizeof(buf) - 1u);
		hare_write_stderr(buf, len);
	}
	__pir_os_abort();
}

void
hare_rt_abort_fixed(const struct hare_str *path, uint64_t line, uint64_t col,
                    uint64_t reason)
{
	const char *r = (reason < 6u) ? fixed_reasons[reason] : "unknown abort";
	struct hare_str msg = {
		.data = (const uint8_t *)r,
		.length = strlen(r),
		.capacity = strlen(r),
	};
	hare_rt_abort(path, line, col, msg);
}

uint8_t
hare_rt_ensure(struct hare_slice *s, size_t membsz)
{
	size_t cap = s->capacity;
	if (cap >= s->length) {
		return 1;
	}
	while (cap < s->length) {
		if (cap == 0) {
			cap = s->length;
		} else {
			if (cap > (SIZE_MAX / 2u)) {
				static const char oom_msg[] = "Abort: slice out of memory (overflow)\n";
				hare_write_stderr(oom_msg, sizeof(oom_msg) - 1u);
				__pir_os_abort();
				return 0;
			}
			cap *= 2u;
		}
	}
	if (membsz != 0 && cap > SIZE_MAX / membsz) {
		return 0;
	}
	size_t bytes = cap * membsz;
	if (bytes == 0) {
		__pir_os_free(s->data);
		s->data = NULL;
		s->capacity = cap;
		return 1;
	}
	if (bytes > (size_t)INT64_MAX) {
		return 0;
	}
	void *data = __pir_os_realloc(s->data, (int64_t)bytes);
	if (!data) {
		return 0;
	}
	s->data = data;
	s->capacity = cap;
	return 1;
}

void
hare_rt_unensure(struct hare_slice *s, size_t membsz)
{
	size_t cap = s->capacity;
	if (cap <= s->length) {
		return;
	}
	while (cap > s->length) {
		cap /= 2u;
	}
	if (cap > SIZE_MAX / 2u) {
		return;
	}
	cap *= 2u;
	if (cap >= s->capacity) {
		return;
	}
	if (membsz != 0 && cap > SIZE_MAX / membsz) {
		return;
	}
	size_t bytes = cap * membsz;
	if (bytes == 0) {
		__pir_os_free(s->data);
		s->data = NULL;
		s->capacity = cap;
		return;
	}
	if (bytes > (size_t)INT64_MAX) {
		return;
	}
	void *data = __pir_os_realloc(s->data, (int64_t)bytes);
	if (data) {
		s->data = data;
		s->capacity = cap;
	}
}

void *
hare_rt_malloc(size_t n)
{
	if (n > (size_t)INT64_MAX) {
		return NULL;
	}
	return __pir_os_alloc((int64_t)(n == 0 ? 1u : n));
}

void
hare_rt_free(void *p)
{
	__pir_os_free(p);
}

void
hare_rt_memcpy(void *dst, const void *src, size_t n)
{
	if (n > 0) {
		memcpy(dst, src, n);
	}
}

void
hare_rt_memmove(void *dst, const void *src, size_t n)
{
	if (n > 0) {
		memmove(dst, src, n);
	}
}

void
hare_rt_memset(void *dst, uint8_t val, size_t n)
{
	if (n > 0) {
		memset(dst, (int)val, n);
	}
}

uint8_t
hare_rt_strcmp(struct hare_str a, struct hare_str b)
{
	if (a.length != b.length) {
		return 0;
	}
	if (a.length == 0) {
		return 1;
	}
	return (memcmp(a.data, b.data, a.length) == 0) ? 1 : 0;
}
