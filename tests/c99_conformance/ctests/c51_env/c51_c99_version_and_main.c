/*
 * ISO C99 §5.1.2.2.3, §6.4.2.2, §6.10.8:
 * - __STDC__ == 1, __STDC_VERSION__ == 199901L, __STDC_HOSTED__ == 1
 * - __STDC_NO_COMPLEX__ MUST NOT be defined in hosted C99
 * - __func__ predefined identifier in functions
 * - Implicit return 0 on reaching closing brace of main()
 */
/* C99-EXPECT: exit-zero */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef __STDC__
#error "__STDC__ must be defined"
#endif
#if __STDC_VERSION__ != 199901L
#error "__STDC_VERSION__ must be 199901L in C99 mode"
#endif
#if __STDC_HOSTED__ != 1
#error "__STDC_HOSTED__ must be 1"
#endif
#ifdef __STDC_NO_COMPLEX__
#error "__STDC_NO_COMPLEX__ must not be defined in hosted C99"
#endif

static const char *helper_func_name(void) {
    return __func__;
}

int main(void) {
    if (strcmp(__func__, "main") != 0) {
        return 1;
    }
    if (strcmp(helper_func_name(), "helper_func_name") != 0) {
        return 2;
    }
    if (sizeof(__func__) != 5) {
        return 3;
    }
    /* C99 §5.1.2.2.3p1: reaching the } of main() returns 0 */
}
