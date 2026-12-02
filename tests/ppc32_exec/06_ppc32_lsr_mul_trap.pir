// Regression test for T4-2 on PPC32: counted-loop LSR must not eliminate
// trapping ADD/MUL [trap_s|trap_u] instructions.

func @lsr_trap_mul(%base: ptr, %stride: i32) -> i32 cc "c" noinline nounwind {
.entry:
    jmp .loop(0, 0)

.loop(%i: i32, %acc: i32):
    %off = mul.i32 %i, %stride [trap_u]
    %p = ptr_add.i32 %base, %off
    %v = load.i8 %p, align 1
    %ve = zext.i32 %v
    %acc2 = add.i32 %acc, %ve
    %i2 = add.i32 %i, 1
    %cond = cmp_lt_s.i32 %i2, 4
    br %cond, .loop(%i2, %acc2), .done(%acc2)

.done(%res: i32):
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %buf = alloca [16 x i8], align 4
    %p5 = elem_ptr [16 x i8], %buf, 5
    %p6 = elem_ptr [16 x i8], %buf, 6
    %p7 = elem_ptr [16 x i8], %buf, 7
    %p8 = elem_ptr [16 x i8], %buf, 8
    store.i8 10, %p5, align 1
    store.i8 20, %p6, align 1
    store.i8 30, %p7, align 1
    store.i8 40, %p8, align 1
    // First check non-overflowing stride = 1: buf[5..8] = 10+20+30+40 = 100.
    %ok_sum = call @lsr_trap_mul(%p5, 1)
    %ok = cmp_eq.i32 %ok_sum, 100
    br %ok, .trap_case, .fail
.fail:
    ret 1
.trap_case:
    // stride = -1 (0xFFFFFFFF unsigned): i=2 -> 2 * 0xFFFFFFFF overflows unsigned -> must trap (132)!
    %r = call @lsr_trap_mul(%p8, -1)
    ret 0
}
