; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: shl.i32 %x, 13
; EXPECT_LIR_CONTAINS: shr.i32 %x, 8
; EXPECT_LIR_NOT_CONTAINS: rotr.i64
; EXPECT_LIR_NOT_CONTAINS: rotl.i64
; EXPECT_RET: 0
; Verifies 32-bit wide_int i64 constant/variable rotate lowering (k=32 swap,
; k<32, k>32, variable k) and GVN consecutive constant shift folding.

.target "riscv32imafc-unknown-elf"

.proc @rot64_c32 (%x: i64) : i64, cc "c", noinline
entry:
    %r = rotr.i64 %x, 32
    ret %r
.endproc

.proc @rot64_c19 (%x: i64) : i64, cc "c", noinline
entry:
    %s1 = shr.i64 %x, 19
    %s2 = shl.i64 %x, 45
    %r  = or.i64 %s1, %s2
    ret %r
.endproc

.proc @rot64_c41 (%x: i64) : i64, cc "c", noinline
entry:
    %r = rotr.i64 %x, 41
    ret %r
.endproc

.proc @rot64_var (%x: i64, %k: i64) : i64, cc "c", noinline
entry:
    %r = rotr.i64 %x, %k
    ret %r
.endproc

.proc @rotl64_var (%x: i64, %k: i64) : i64, cc "c", noinline
entry:
    %r = rotl.i64 %x, %k
    ret %r
.endproc

.proc @shift_fold (%x: i32) : i32, cc "c", noinline
entry:
    %a1 = shl.i32 %x, 1
    %a2 = shl.i32 %a1, 12
    %b1 = shr.i32 %x, 3
    %b2 = shr.i32 %b1, 5
    %r  = xor.i32 %a2, %b2
    ret %r
.endproc

.proc export @main () : i32, cc "c"
entry:
    %x = const.i64 0x0123456789ABCDEF

    %r32 = call @rot64_c32(%x)
    %ok1 = cmp_eq.i64 %r32, 0x89ABCDEF01234567

    %r19 = call @rot64_c19(%x)
    %v19 = call @rot64_var(%x, 19)
    %ok2 = cmp_eq.i64 %r19, %v19
    %ok3 = cmp_eq.i64 %r19, 0x79BDE02468ACF135

    %r41 = call @rot64_c41(%x)
    %v41 = call @rot64_var(%x, 41)
    %ok4 = cmp_eq.i64 %r41, %v41

    %v0  = call @rot64_var(%x, 0)
    %ok5 = cmp_eq.i64 %v0, %x

    %v32 = call @rot64_var(%x, 32)
    %ok6 = cmp_eq.i64 %v32, %r32

    %l19 = call @rotl64_var(%r19, 19)
    %ok7 = cmp_eq.i64 %l19, %x

    %sf  = call @shift_fold(0x12345678)
    ; (0x12345678 << 13) ^ (0x12345678 >> 8) = 0x8ACF0000 ^ 0x00123456 = 0x8ADD3456
    %ok8 = cmp_eq.i32 %sf, 0x8ADD3456

    %t1 = and.i8 %ok1, %ok2
    %t2 = and.i8 %ok3, %ok4
    %t3 = and.i8 %ok5, %ok6
    %t4 = and.i8 %ok7, %ok8
    %u1 = and.i8 %t1, %t2
    %u2 = and.i8 %t3, %t4
    %all = and.i8 %u1, %u2
    %ret = select.i32 %all, 0, 1
    ret %ret
.endproc
