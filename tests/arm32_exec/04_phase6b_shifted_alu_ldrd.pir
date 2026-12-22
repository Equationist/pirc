; Phase 6B ARM32 test:
;   1. Shifted-operand ALU fusion (add/sub/and/or/xor/bic with lsl/lsr/asr/ror #k)
;   2. Disjoint shift-OR into XOR fusion (64-bit rotate-XOR)
;   3. ARM32 ldrd/strd (strict 8-byte alignment + even register pair r2k/r2k+1)

.proc @arm32_shifted_alu (%a: i32, %b: i32, %c: i32) : i32, noinline
entry:
    %s1 = shl.i32 %b, 4
    %r1 = add.i32 %a, %s1
    %s2 = shr.i32 %c, 3
    %r2 = sub.i32 %r1, %s2
    %s3 = sar.i32 %a, 5
    %r3 = xor.i32 %r2, %s3
    %s4 = shr.i32 %c, 6
    %n4 = xor.i32 %s4, -1
    %r4 = and.i32 %r3, %n4
    %s5 = shl.i32 %b, 9
    %r5 = or.i32 %r4, %s5
    ret %r5
.endproc

.proc @arm32_rot_xor (%x: i64, %y: i64) : i64, noinline
entry:
    %r1 = shr.i64 %y, 19
    %l1 = shl.i64 %y, 45
    %rot1 = or.i64 %r1, %l1
    %t1 = xor.i64 %x, %rot1
    %r2 = shr.i64 %y, 28
    %l2 = shl.i64 %y, 36
    %rot2 = or.i64 %r2, %l2
    %t2 = xor.i64 %t1, %rot2
    ret %t2
.endproc

.proc @arm32_pair_ops (%dst: ptr, %src: ptr) : i64, noinline
entry:
    %lo = load.i32 %src, align 8
    %p4 = ptr_add.i32 %src, 4
    %hi = load.i32 %p4, align 4
    store.i32 %lo, %dst, align 8
    %d4 = ptr_add.i32 %dst, 4
    store.i32 %hi, %d4, align 4
    %lo64 = zext.i64 %lo
    %hi64 = zext.i64 %hi
    %hi_sh = shl.i64 %hi64, 32
    %res = or.i64 %lo64, %hi_sh
    ret %res
.endproc

.proc export @main () : i32
entry:
    %sbuf = alloca.ptr 16, align 8
    %dbuf = alloca.ptr 16, align 8
    store.i32 19088743, %sbuf, align 8
    %sp4 = ptr_add.i32 %sbuf, 4
    store.i32 -1985229329, %sp4, align 4
    %m1 = call @arm32_shifted_alu(305419896, -1698898192, 19088743)
    %r64 = call @arm32_rot_xor(81985529216486895: i64, -81985529216486896: i64)
    %p64 = call @arm32_pair_ops(%dbuf, %sbuf)
    %d0 = load.i32 %dbuf, align 8
    %dp4 = ptr_add.i32 %dbuf, 4
    %d1 = load.i32 %dp4, align 4
    %mix64 = xor.i64 %r64, %p64
    %hi64 = shr.i64 %mix64, 32
    %m2 = trunc.i32 %mix64
    %m3 = trunc.i32 %hi64
    %t0 = xor.i32 %m1, %m2
    %t1 = xor.i32 %t0, %m3
    %t2 = xor.i32 %t1, %d0
    %t3 = xor.i32 %t2, %d1
    %retv = and.i32 %t3, 127
    ret %retv
.endproc
