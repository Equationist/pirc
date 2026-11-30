#include "hdr.h"

static int tu_bias = 200;

static inline int same_name_static_inline(int x) {
    return x + tu_bias;
}

/* External declaration in same TU as inline definition emits external def (§6.7.4p6) */
extern int shared_c99_inline(int x);

fn_ptr_t tu2_get_shared_ptr(void) {
    return &shared_c99_inline;
}

int tu2_call_local_static_inline(int x) {
    return same_name_static_inline(x);
}
