; Regression: Intel 8051 MI_AVR_ATOMIC_RMW must support all 11 PirRmwOp ops
; (xchg, add, sub, and, or, xor, nand, min_s, min_u, max_s, max_u) at both i8 and i16,
; including signed overflow boundary comparisons (-128 vs 127, -32768 vs 32767).
.target "i8051-unknown-elf"

.proc @test_i8 () : i16, nounwind, noinline
entry:
    %p = alloca.ptr 1, align 1
    store.i8 10, %p, align 1
    %o0 = atomic_rmw.xchg.i8 %p, 0x3C [seq_cst]       ; old=10, new=0x3C
    %o1 = atomic_rmw.add.i8  %p, 0x15 [seq_cst]       ; old=0x3C, new=0x51
    %o2 = atomic_rmw.sub.i8  %p, 0x11 [seq_cst]       ; old=0x51, new=0x40
    %o3 = atomic_rmw.or.i8   %p, 0x0F [seq_cst]       ; old=0x40, new=0x4F
    %o4 = atomic_rmw.and.i8  %p, 0x33 [seq_cst]       ; old=0x4F, new=0x03
    %o5 = atomic_rmw.xor.i8  %p, 0x55 [seq_cst]       ; old=0x03, new=0x56
    %o6 = atomic_rmw.nand.i8 %p, 0x0F [seq_cst]       ; old=0x56, new=~(0x56&0x0F)=0xF9 (-7)
    ; Signed min/max across overflow boundary: old=0xF9 (-7)
    %o7 = atomic_rmw.min_s.i8 %p, 127 [seq_cst]       ; old=-7 <s 127 -> keep -7 (0xF9)
    %o8 = atomic_rmw.min_s.i8 %p, -128 [seq_cst]      ; old=-7 >s -128 -> take -128 (0x80)
    %o9 = atomic_rmw.max_s.i8 %p, -100 [seq_cst]      ; old=-128 <s -100 -> take -100 (0x9C)
    %oa = atomic_rmw.max_s.i8 %p, 127 [seq_cst]       ; old=-100 <s 127 -> take 127 (0x7F)
    %ob = atomic_rmw.max_s.i8 %p, -128 [seq_cst]      ; old=127 >s -128 -> keep 127 (0x7F)
    ; Unsigned min/max: old=0x7F (127)
    %oc = atomic_rmw.max_u.i8 %p, 200 [seq_cst]       ; 127 <u 200 -> take 200 (0xC8)
    %od = atomic_rmw.max_u.i8 %p, 50 [seq_cst]        ; 200 >u 50 -> keep 200 (0xC8)
    %oe = atomic_rmw.min_u.i8 %p, 250 [seq_cst]       ; 200 <u 250 -> keep 200 (0xC8)
    %of = atomic_rmw.min_u.i8 %p, 42 [seq_cst]        ; 200 >u 42 -> take 42 (0x2A)
    %fin = load.i8 %p, align 1

    ; Fold all observed values into a deterministic checksum
    %a0 = zext.i16 %o0
    %a1 = zext.i16 %o1
    %a2 = zext.i16 %o2
    %a3 = zext.i16 %o3
    %a4 = zext.i16 %o4
    %a5 = zext.i16 %o5
    %a6 = zext.i16 %o6
    %a7 = zext.i16 %o7
    %a8 = zext.i16 %o8
    %a9 = zext.i16 %o9
    %aa = zext.i16 %oa
    %ab = zext.i16 %ob
    %ac = zext.i16 %oc
    %ad = zext.i16 %od
    %ae = zext.i16 %oe
    %af = zext.i16 %of
    %ag = zext.i16 %fin

    %s0 = add.i16 %a0, %a1
    %s1 = add.i16 %s0, %a2
    %s2 = add.i16 %s1, %a3
    %s3 = add.i16 %s2, %a4
    %s4 = add.i16 %s3, %a5
    %s5 = add.i16 %s4, %a6
    %s6 = xor.i16 %s5, %a7
    %s7 = add.i16 %s6, %a8
    %s8 = xor.i16 %s7, %a9
    %s9 = add.i16 %s8, %aa
    %sa = xor.i16 %s9, %ab
    %sb = add.i16 %sa, %ac
    %sc = xor.i16 %sb, %ad
    %sd = add.i16 %sc, %ae
    %se = xor.i16 %sd, %af
    %sf = add.i16 %se, %ag
    ret %sf
.endproc

.proc @test_i16 () : i16, nounwind, noinline
entry:
    %p = alloca.ptr 2, align 2
    store.i16 1000, %p, align 2
    %o0 = atomic_rmw.xchg.i16 %p, 0x1234 [seq_cst]    ; old=1000, new=0x1234
    %o1 = atomic_rmw.add.i16  %p, 0x0506 [seq_cst]    ; old=0x1234, new=0x173A
    %o2 = atomic_rmw.sub.i16  %p, 0x0700 [seq_cst]    ; old=0x173A, new=0x103A
    %o3 = atomic_rmw.or.i16   %p, 0x00C5 [seq_cst]    ; old=0x103A, new=0x10FF
    %o4 = atomic_rmw.and.i16  %p, 0x0F0F [seq_cst]    ; old=0x10FF, new=0x000F
    %o5 = atomic_rmw.xor.i16  %p, 0xA5A5 [seq_cst]    ; old=0x000F, new=0xA5AA
    %o6 = atomic_rmw.nand.i16 %p, 0x0F0F [seq_cst]    ; old=0xA5AA, new=~(0x050A)=0xFAF5 (-1291)
    ; Signed min/max across 16-bit overflow boundary: old=-1291 (0xFAF5)
    %o7 = atomic_rmw.min_s.i16 %p, 32767 [seq_cst]    ; -1291 <s 32767 -> keep -1291
    %o8 = atomic_rmw.min_s.i16 %p, -32768 [seq_cst]   ; -1291 >s -32768 -> take -32768 (0x8000)
    %o9 = atomic_rmw.max_s.i16 %p, -32767 [seq_cst]   ; -32768 <s -32767 -> take -32767 (0x8001)
    %oa = atomic_rmw.max_s.i16 %p, 32767 [seq_cst]    ; -32767 <s 32767 -> take 32767 (0x7FFF)
    %ob = atomic_rmw.max_s.i16 %p, -32768 [seq_cst]   ; 32767 >s -32768 -> keep 32767 (0x7FFF)
    ; Unsigned min/max: old=0x7FFF (32767)
    %oc = atomic_rmw.max_u.i16 %p, 40000 [seq_cst]    ; 32767 <u 40000 -> take 40000 (0x9C40)
    %od = atomic_rmw.max_u.i16 %p, 1000 [seq_cst]     ; 40000 >u 1000 -> keep 40000
    %oe = atomic_rmw.min_u.i16 %p, 60000 [seq_cst]    ; 40000 <u 60000 -> keep 40000
    %of = atomic_rmw.min_u.i16 %p, 12345 [seq_cst]    ; 40000 >u 12345 -> take 12345
    %fin = load.i16 %p, align 2

    %s0 = add.i16 %o0, %o1
    %s1 = xor.i16 %s0, %o2
    %s2 = add.i16 %s1, %o3
    %s3 = xor.i16 %s2, %o4
    %s4 = add.i16 %s3, %o5
    %s5 = xor.i16 %s4, %o6
    %s6 = add.i16 %s5, %o7
    %s7 = xor.i16 %s6, %o8
    %s8 = add.i16 %s7, %o9
    %s9 = xor.i16 %s8, %oa
    %sa = add.i16 %s9, %ob
    %sb = xor.i16 %sa, %oc
    %sc = add.i16 %sb, %od
    %sd = xor.i16 %sc, %oe
    %se = add.i16 %sd, %of
    %sf = xor.i16 %se, %fin
    ret %sf
.endproc

.proc export @main () : i32, nounwind
entry:
    %r8  = call @test_i8()
    %r16 = call @test_i16()
    %mix = xor.i16 %r8, %r16
    %lo  = and.i16 %mix, 0xFF
    %res = zext.i32 %lo
    ret %res
.endproc
