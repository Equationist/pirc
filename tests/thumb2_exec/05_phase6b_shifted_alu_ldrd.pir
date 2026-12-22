; Phase 6B Thumb-2 test:
;   1. Shifted-operand ALU fusion: add/sub/and/or/xor/bic with lsl/lsr/asr/ror #k
;   2. Disjoint shift-OR into XOR fusion (64-bit Ascon-style rotate-XOR)
;   3. Adjacent 32-bit ldrd/strd pair fusion (forward + reversed + stack + unaligned guard)

.proc @shifted_alu_mix (%a: i32, %b: i32, %c: i32) : i32, noinline
entry:
    %s1 = shl.i32 %b, 3
    %r1 = add.i32 %a, %s1
    %s2 = shr.i32 %c, 5
    %r2 = sub.i32 %r1, %s2
    %s3 = sar.i32 %a, 2
    %r3 = xor.i32 %r2, %s3
    %s4 = shl.i32 %c, 7
    %n4 = xor.i32 %s4, -1
    %r4 = and.i32 %r3, %n4
    %s5 = shr.i32 %b, 11
    %r5 = or.i32 %r4, %s5
    ret %r5
.endproc

; 64-bit rotate-XOR (split into 32-bit disjoint shift-OR feeding XOR)
.proc @ascon_rot_xor (%x: i64, %y: i64) : i64, noinline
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

; Adjacent aligned 32-bit pair loads/stores (ldrd/strd candidates) + reversed order
.proc @pair_copy_swap (%dst: ptr, %src: ptr) : i32, noinline
entry:
    %w0 = load.i32 %src, align 8
    %p1 = ptr_add.i32 %src, 4
    %w1 = load.i32 %p1, align 4
    %p2 = ptr_add.i32 %src, 8
    %w2 = load.i32 %p2, align 8
    %p3 = ptr_add.i32 %src, 12
    %w3 = load.i32 %p3, align 4
    ; Store first pair forward, second pair reversed
    store.i32 %w1, %dst, align 8
    %d1 = ptr_add.i32 %dst, 4
    store.i32 %w0, %d1, align 4
    %d3 = ptr_add.i32 %dst, 12
    store.i32 %w2, %d3, align 4
    %d2 = ptr_add.i32 %dst, 8
    store.i32 %w3, %d2, align 8
    %s0 = add.i32 %w0, %w1
    %s1 = add.i32 %w2, %w3
    %res = xor.i32 %s0, %s1
    ret %res
.endproc

; Unaligned (align 1) adjacent 32-bit loads must NOT fault or emit ldrd on odd address.
.proc @unaligned_pair_sum (%p: ptr) : i32, noinline
entry:
    %a = load.i32 %p, align 1
    %p4 = ptr_add.i32 %p, 4
    %b = load.i32 %p4, align 1
    %s = add.i32 %a, %b
    ret %s
.endproc

.proc export @main () : i32
entry:
    %sbuf = alloca.ptr 16, align 8
    %dbuf = alloca.ptr 16, align 8
    %ubuf = alloca.ptr 12, align 4
    store.i32 305419896, %sbuf, align 8
    %sp1 = ptr_add.i32 %sbuf, 4
    store.i32 -1698898192, %sp1, align 4
    %sp2 = ptr_add.i32 %sbuf, 8
    store.i32 19088743, %sp2, align 8
    %sp3 = ptr_add.i32 %sbuf, 12
    store.i32 -1985229329, %sp3, align 4

    %m1 = call @shifted_alu_mix(305419896, -1698898192, 19088743)
    %r64 = call @ascon_rot_xor(81985529216486895: i64, -81985529216486896: i64)
    %rhi = shr.i64 %r64, 32
    %rlo32 = trunc.i32 %r64
    %rhi32 = trunc.i32 %rhi
    %m2 = xor.i32 %rlo32, %rhi32

    %m3 = call @pair_copy_swap(%dbuf, %sbuf)
    %dw0 = load.i32 %dbuf, align 8
    %dp1 = ptr_add.i32 %dbuf, 4
    %dw1 = load.i32 %dp1, align 4
    %dp2 = ptr_add.i32 %dbuf, 8
    %dw2 = load.i32 %dp2, align 8
    %dp3 = ptr_add.i32 %dbuf, 12
    %dw3 = load.i32 %dp3, align 4

    ; Unaligned 1-byte offset access inside ubuf
    store.i32 287454020, %ubuf, align 4
    %u4 = ptr_add.i32 %ubuf, 4
    store.i32 1432778632, %u4, align 4
    %u8 = ptr_add.i32 %ubuf, 8
    store.i32 -1716868436, %u8, align 4
    %u1 = ptr_add.i32 %ubuf, 1
    %m4 = call @unaligned_pair_sum(%u1)

    %t0 = xor.i32 %m1, %m2
    %t1 = xor.i32 %t0, %m3
    %t2 = xor.i32 %t1, %m4
    %t3 = xor.i32 %t2, %dw0
    %t4 = xor.i32 %t3, %dw1
    %t5 = xor.i32 %t4, %dw2
    %t6 = xor.i32 %t5, %dw3
    %retv = and.i32 %t6, 127
    ret %retv
.endproc
