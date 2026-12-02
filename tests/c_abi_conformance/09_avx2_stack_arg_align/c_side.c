#include <stdint.h>

typedef float v8f32 __attribute__((vector_size(32)));

int check_avx2_stack_align(double a0, double a1, double a2, double a3,
                           double a4, double a5, double a6, double a7,
                           v8f32 v8);

int check_avx2_stack_align(double a0, double a1, double a2, double a3,
                           double a4, double a5, double a6, double a7,
                           v8f32 v8) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    (void)a4; (void)a5; (void)a6; (void)a7;
    uintptr_t incoming_arg = (uintptr_t)__builtin_frame_address(0) + 16u;
    if ((incoming_arg % 32u) != 0u) return 1;
    for (int i = 0; i < 8; ++i) {
        if (v8[i] != 3.5f) return 2;
    }
    return 0;
}
