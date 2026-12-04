// Regression test for Audit B7a (ARM32 / Thumb-2 / Thumb-1):
// When an abi_force_stack GP argument (e.g. a 20-byte struct or split i64 forced to stack
// when gp_used < 4) is placed on the stack, gp_used MUST saturate to 4 so:
//   1. Trailing GP arguments do NOT backfill remaining r0..r3 slots.
//   2. va_start points past the fixed stack arguments instead of into r0..r3 save area.
target "thumbv7em-none-eabihf"

type @Big5 = { i32, i32, i32, i32, i32 }

func @va_after_big(%a0: i32, %big: byval(@Big5), %tail: i32, ...) -> i32 cc "c" noinline nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %v0 = va_arg.i32 %ap
    %v1 = va_arg.i32 %ap
    va_end %ap
    %p0 = field_ptr @Big5, %big, 0
    %p4 = field_ptr @Big5, %big, 4
    %b0 = load.i32 %p0, align 4
    %b4 = load.i32 %p4, align 4
    %s0 = add.i32 %a0, %b0 [wrap]
    %s1 = add.i32 %s0, %b4 [wrap]
    %s2 = add.i32 %s1, %tail [wrap]
    %s3 = add.i32 %s2, %v0 [wrap]
    %s4 = add.i32 %s3, %v1 [wrap]
    ret %s4
}

func @va_after_i64_align(%a0: i32, %a1: i32, %a2: i32, %pair: i64, %tail: i32, ...) -> i32 cc "c" noinline nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %v0 = va_arg.i32 %ap
    va_end %ap
    %lo = trunc.i32 %pair
    %s0 = add.i32 %a0, %a1 [wrap]
    %s1 = add.i32 %s0, %a2 [wrap]
    %s2 = add.i32 %s1, %lo [wrap]
    %s3 = add.i32 %s2, %tail [wrap]
    %s4 = add.i32 %s3, %v0 [wrap]
    ret %s4
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %s = alloca @Big5, align 4
    %f0 = field_ptr @Big5, %s, 0
    %f1 = field_ptr @Big5, %s, 1
    %f2 = field_ptr @Big5, %s, 2
    %f3 = field_ptr @Big5, %s, 3
    %f4 = field_ptr @Big5, %s, 4
    store.i32 10, %f0, align 4
    store.i32 20, %f1, align 4
    store.i32 30, %f2, align 4
    store.i32 40, %f3, align 4
    store.i32 50, %f4, align 4

    %c100 = const.i32 100
    %c200 = const.i32 200
    %c60  = const.i32 60
    // 1 + 10 + 50 + 7 + 100 + 200 = 368
    %r1 = call @va_after_big(1, %s, 7, %c100, %c200)
    // 2 + 3 + 4 + 1000 + 5 + 60 = 1074
    %r2 = call @va_after_i64_align(2, 3, 4, 1000, 5, %c60)

    %ok1 = cmp_eq.i32 %r1, 368
    %ok2 = cmp_eq.i32 %r2, 1074
    %ok  = and.i8 %ok1, %ok2
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
