#ifndef PR33763_INLINE_H
#define PR33763_INLINE_H

inline int shared_c99_inline(int x) {
    return x * 3 + 1;
}

typedef int (*fn_ptr_t)(int);
fn_ptr_t tu2_get_shared_ptr(void);
int tu2_call_local_static_inline(int x);

#endif
