/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Strict ISO C99 (ISO/IEC 9899:1999) conformance test reporting harness
 * (inspired by ACVC REPORT).
 */
#ifndef C99_TEST_H
#define C99_TEST_H

#include <math.h>
#include <stdio.h>
#include <string.h>

static const char *c99_test_name_ = "unknown";
static int c99_checks_total_ = 0;
static int c99_checks_failed_ = 0;

static void c99_begin_(const char *name, const char *desc) {
    c99_test_name_ = name;
    c99_checks_total_ = 0;
    c99_checks_failed_ = 0;
    printf("---- %s: %s ----\n", name, desc);
}

static void c99_fail_(int line, const char *expr, const char *msg) {
    c99_checks_failed_++;
    if (msg && msg[0] != '\0') {
        printf("   * FAIL line %d: %s (%s)\n", line, expr, msg);
    } else {
        printf("   * FAIL line %d: %s\n", line, expr);
    }
}

static void c99_check_(int cond, int line, const char *expr) {
    c99_checks_total_++;
    if (!cond) {
        c99_fail_(line, expr, "");
    }
}

static void c99_check_ll_(long long got, long long want, int line, const char *expr) {
    c99_checks_total_++;
    if (got != want) {
        c99_checks_failed_++;
        printf("   * FAIL line %d: %s (got %lld, want %lld)\n", line, expr, got, want);
    }
}

static void c99_check_ull_(unsigned long long got, unsigned long long want, int line, const char *expr) {
    c99_checks_total_++;
    if (got != want) {
        c99_checks_failed_++;
        printf("   * FAIL line %d: %s (got 0x%llx, want 0x%llx)\n", line, expr, got, want);
    }
}

static void c99_check_str_(const char *got, const char *want, int line, const char *expr) {
    c99_checks_total_++;
    if (!got || !want || strcmp(got, want) != 0) {
        c99_checks_failed_++;
        printf("   * FAIL line %d: %s (got \"%s\", want \"%s\")\n",
               line, expr, got ? got : "(null)", want ? want : "(null)");
    }
}

static void c99_check_dbl_(double got, double want, double eps, int line, const char *expr) {
    double diff = got - want;
    if (diff < 0.0) {
        diff = -diff;
    }
    c99_checks_total_++;
    if (!(diff <= eps)) {
        c99_checks_failed_++;
        printf("   * FAIL line %d: %s (got %.17g, want %.17g, eps %.3g)\n",
               line, expr, got, want, eps);
    }
}

static int c99_end_(void) {
    if (c99_checks_failed_ == 0 && c99_checks_total_ > 0) {
        printf("==== %s PASSED (%d checks) ====\n", c99_test_name_, c99_checks_total_);
        return 0;
    }
    if (c99_checks_total_ == 0) {
        printf("**** %s FAILED (no checks executed) ****\n", c99_test_name_);
        return 1;
    }
    printf("**** %s FAILED (%d/%d checks failed) ****\n",
           c99_test_name_, c99_checks_failed_, c99_checks_total_);
    return 1;
}

#define C99_BEGIN(name, desc) c99_begin_((name), (desc))
#define C99_CHECK(cond) c99_check_((cond) ? 1 : 0, __LINE__, #cond)
#define C99_CHECK_EQ(got, want) c99_check_ll_((long long)(got), (long long)(want), __LINE__, #got " == " #want)
#define C99_CHECK_UEQ(got, want) c99_check_ull_((unsigned long long)(got), (unsigned long long)(want), __LINE__, #got " == " #want)
#define C99_CHECK_STR(got, want) c99_check_str_((got), (want), __LINE__, #got " == " #want)
#define C99_CHECK_DBL(got, want, eps) c99_check_dbl_((double)(got), (double)(want), (double)(eps), __LINE__, #got " ~= " #want)
#define C99_FAIL(msg) do { c99_checks_total_++; c99_fail_(__LINE__, "FAIL", (msg)); } while (0)
#define C99_END() return c99_end_()

/* Prevent constant folding by hiding values through volatile */
static int c99_opaque_int(int x) {
    volatile int v = x;
    return v;
}

static long long c99_opaque_ll(long long x) {
    volatile long long v = x;
    return v;
}

static unsigned long long c99_opaque_ull(unsigned long long x) {
    volatile unsigned long long v = x;
    return v;
}

static double c99_opaque_dbl(double x) {
    volatile double v = x;
    return v;
}

static float c99_opaque_flt(float x) {
    volatile float v = x;
    return v;
}

static void c99_use_helpers_(void) {
    (void)c99_opaque_int;
    (void)c99_opaque_ll;
    (void)c99_opaque_ull;
    (void)c99_opaque_dbl;
    (void)c99_opaque_flt;
    (void)c99_check_;
    (void)c99_check_ll_;
    (void)c99_check_ull_;
    (void)c99_check_str_;
    (void)c99_check_dbl_;
    (void)c99_fail_;
    (void)c99_use_helpers_;
}

#endif /* C99_TEST_H */
