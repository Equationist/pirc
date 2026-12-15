; EXPECT_RET: 0
; Regression B3: i128 and f16 global initializers (-S vs -c) + ELF-style custom rodata sections.
.target "aarch64-apple-darwin"

.rodata @g_i128_pos, i128, align 16
    .i128 0x112233445566778899AABBCCDDEEFF01
.enddata

.rodata @g_i128_neg1, i128, align 16
    .i128 -1
.enddata

.rodata @g_i128_neg_carry, i128, align 16
    .i128 -0x00000000000000020000000000000000
.enddata

.rodata @g_i128_neg_mixed, i128, align 16
    .i128 -0x00000000000000010000000000000005
.enddata

.rodata @g_f16_vals, align 2
    .f16 1.5, f16:0x3C00, -2.0, 3
.enddata

.rodata @g_f16_scalar, f16, align 2
    .f16 0.5
.enddata

.rodata @g_custom_ro, i32, section ".rodata.b3_test", align 4
    .i32 77
.enddata

.rodata @g_custom_relro, section ".data.rel.ro.b3_test", align 8
    .ptr @g_custom_ro
.enddata

.proc export @main () : i32, cc "c", nounwind
entry:
    ; 1. Verify positive 128-bit global
    %p0 = addr @g_i128_pos
    %v0 = load.i128 %p0, align 16
    %lo0 = trunc.i64 %v0
    %hi0_128 = shr.i128 %v0, 64
    %hi0 = trunc.i64 %hi0_128
    %ok0a = cmp_eq.i64 %lo0, 0x99AABBCCDDEEFF01
    %ok0b = cmp_eq.i64 %hi0, 0x1122334455667788
    %ok0 = and.i8 %ok0a, %ok0b
    br %ok0, check_neg1, fail1

check_neg1:
    ; 2. Verify -1i128 => hi=0xFFFFFFFFFFFFFFFF, lo=0xFFFFFFFFFFFFFFFF
    %p1 = addr @g_i128_neg1
    %v1 = load.i128 %p1, align 16
    %lo1 = trunc.i64 %v1
    %hi1_128 = shr.i128 %v1, 64
    %hi1 = trunc.i64 %hi1_128
    %ok1a = cmp_eq.i64 %lo1, -1
    %ok1b = cmp_eq.i64 %hi1, -1
    %ok1 = and.i8 %ok1a, %ok1b
    br %ok1, check_neg_carry, fail2

check_neg_carry:
    ; 3. Verify -(2 << 64) => hi=-2, lo=0 (carry into hi when lo==0)
    %p2 = addr @g_i128_neg_carry
    %v2 = load.i128 %p2, align 16
    %lo2 = trunc.i64 %v2
    %hi2_128 = shr.i128 %v2, 64
    %hi2 = trunc.i64 %hi2_128
    %ok2a = cmp_eq.i64 %lo2, 0
    %ok2b = cmp_eq.i64 %hi2, -2
    %ok2 = and.i8 %ok2a, %ok2b
    br %ok2, check_neg_mixed, fail3

check_neg_mixed:
    ; 4. Verify -((1 << 64) + 5) => hi=-2, lo=-5
    %p3 = addr @g_i128_neg_mixed
    %v3 = load.i128 %p3, align 16
    %lo3 = trunc.i64 %v3
    %hi3_128 = shr.i128 %v3, 64
    %hi3 = trunc.i64 %hi3_128
    %ok3a = cmp_eq.i64 %lo3, -5
    %ok3b = cmp_eq.i64 %hi3, -2
    %ok3 = and.i8 %ok3a, %ok3b
    br %ok3, check_f16, fail4

check_f16:
    ; 5. Verify f16 bit patterns: 1.5=0x3E00, 1.0=0x3C00, -2.0=0xC000, 3.0=0x4200, 0.5=0x3800
    %pf = addr @g_f16_vals
    %h0 = load.i16 %pf, align 2
    %pf1 = ptr_add.i64 %pf, 2
    %h1 = load.i16 %pf1, align 2
    %pf2 = ptr_add.i64 %pf, 4
    %h2 = load.i16 %pf2, align 2
    %pf3 = ptr_add.i64 %pf, 6
    %h3 = load.i16 %pf3, align 2
    %pfs = addr @g_f16_scalar
    %h4 = load.i16 %pfs, align 2

    %okf0 = cmp_eq.i16 %h0, 0x3E00
    %okf1 = cmp_eq.i16 %h1, 0x3C00
    %okf2 = cmp_eq.i16 %h2, 0xC000
    %okf3 = cmp_eq.i16 %h3, 0x4200
    %okf4 = cmp_eq.i16 %h4, 0x3800
    %okfa = and.i8 %okf0, %okf1
    %okfb = and.i8 %okf2, %okf3
    %okfc = and.i8 %okfa, %okfb
    %okf  = and.i8 %okfc, %okf4
    br %okf, check_sec, fail5

check_sec:
    ; 6. Verify custom .rodata.* and .data.rel.ro.* globals
    %prr = addr @g_custom_relro
    %pro = load.ptr %prr, align 8
    %rv  = load.i32 %pro, align 4
    %okr = cmp_eq.i32 %rv, 77
    br %okr, pass, fail6

fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
fail4:
    ret 4
fail5:
    ret 5
fail6:
    ret 6
pass:
    ret 0
.endproc
