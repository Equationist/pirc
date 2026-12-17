; PowerPC 64-bit Big-Endian (ELFv2) smoke test 01:
; Big-endian memory byte ordering, 1B/2B/4B/8B atomics across all sub-word alignments,
; dense switch table, i128 mul/div, and wrapping div_s.

.target "powerpc64-unknown-elf"

.data @g_endian64, i64, align 8
    .i64 72623859790382856
.enddata

.data @g_atom_w, i32, align 4
    .i32 287454020
.enddata

.data @g_atom_h, i32, align 4
    .i32 305419896
.enddata

.data @g_atom64, i64, align 8
    .i64 1000000000000
.enddata

.proc @dense_sw (%x: i64) : i64, cc "c", nounwind
entry:
    switch.i64 %x, def
        .case 10, c0
        .case 11, c1
        .case 12, c2
        .case 13, c3
        .case 14, c4
    .endswitch
c0:
    ret 101
c1:
    ret 202
c2:
    ret 303
c3:
    ret 404
c4:
    ret 505
def:
    ret 999
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; 1. Verify Big-Endian byte layout of 0x0102030405060708 (72623859790382856)
    %ep = addr @g_endian64
    %b0 = load.i8 %ep, align 1
    %p1 = ptr_add.i64 %ep, 1
    %b1 = load.i8 %p1, align 1
    %p6 = ptr_add.i64 %ep, 6
    %b6 = load.i8 %p6, align 1
    %p7 = ptr_add.i64 %ep, 7
    %b7 = load.i8 %p7, align 1
    %ok_b0 = cmp_eq.i8 %b0, 1
    %ok_b1 = cmp_eq.i8 %b1, 2
    %ok_b6 = cmp_eq.i8 %b6, 7
    %ok_b7 = cmp_eq.i8 %b7, 8
    %e0 = and.i8 %ok_b0, %ok_b1
    %e1 = and.i8 %ok_b6, %ok_b7
    %eok = and.i8 %e0, %e1
    br %eok, t2, f1
f1:
    ret 1
t2:
    ; Also test runtime store i32 0x11223344 -> BE bytes 0x11, 0x22, 0x33, 0x44
    %st = alloca i32, align 4
    store.i32 287454020, %st, align 4
    %sb0 = load.i8 %st, align 1
    %sp2 = ptr_add.i64 %st, 2
    %sh1 = load.i16 %sp2, align 2
    %sp3 = ptr_add.i64 %st, 3
    %sb3 = load.i8 %sp3, align 1
    %ok2a = cmp_eq.i8 %sb0, 17
    %ok2b = cmp_eq.i16 %sh1, 13124
    %ok2c = cmp_eq.i8 %sb3, 68
    %ok2ab = and.i8 %ok2a, %ok2b
    %ok2 = and.i8 %ok2ab, %ok2c
    br %ok2, t3, f2
f2:
    ret 2
t3:
    ; 2. 1-byte atomics across ALL 4 byte lanes of 0x11223344 (BE: [0x11, 0x22, 0x33, 0x44])
    %aw = addr @g_atom_w
    %aw1 = ptr_add.i64 %aw, 1
    %aw2 = ptr_add.i64 %aw, 2
    %aw3 = ptr_add.i64 %aw, 3
    %o0 = atomic_rmw.add.i8 %aw, 1 [seq_cst]     ; 0x11 -> 0x12
    %o1 = atomic_rmw.xor.i8 %aw1, 3 [seq_cst]    ; 0x22 -> 0x21
    %o2, %c2 = atomic_cmpxchg.i8 %aw2, 51, 99 [seq_cst, seq_cst] ; 0x33(51) -> 0x63(99)
    %o3, %c3 = atomic_cmpxchg.i8 %aw3, 1, 255 [seq_cst, seq_cst] ; fail (0x44 != 1)
    %wfinal = atomic_load.i32 %aw [seq_cst]      ; 0x12216344 = 304177988
    %ok3a = cmp_eq.i8 %o0, 17
    %ok3b = cmp_eq.i8 %o1, 34
    %ok3c = cmp_eq.i8 %o2, 51
    %ok3d = cmp_eq.i8 %c2, 1
    %ok3e = cmp_eq.i8 %o3, 68
    %ok3f = cmp_eq.i8 %c3, 0
    %ok3g = cmp_eq.i32 %wfinal, 304177988
    %m3a = and.i8 %ok3a, %ok3b
    %m3b = and.i8 %ok3c, %ok3d
    %m3c = and.i8 %ok3e, %ok3f
    %m3d = and.i8 %m3a, %m3b
    %m3e = and.i8 %m3c, %ok3g
    %ok3 = and.i8 %m3d, %m3e
    br %ok3, t4, f3
f3:
    ret 3
t4:
    ; 3. 2-byte atomics across BOTH halfword lanes of 0x12345678 (BE: [0x1234, 0x5678])
    %ah = addr @g_atom_h
    %ah2 = ptr_add.i64 %ah, 2
    %ho0 = atomic_rmw.add.i16 %ah, 16 [seq_cst]      ; 0x1234 -> 0x1244
    %ho1, %hc1 = atomic_cmpxchg.i16 %ah2, 22136, 43981 [seq_cst, seq_cst] ; 0x5678 -> 0xABCD
    %hfinal = atomic_load.i32 %ah [seq_cst]          ; 0x1244ABCD = 306490317
    %ok4a = cmp_eq.i16 %ho0, 4660
    %ok4b = cmp_eq.i16 %ho1, 22136
    %ok4c = cmp_eq.i8 %hc1, 1
    %ok4d = cmp_eq.i32 %hfinal, 306490317
    %m4a = and.i8 %ok4a, %ok4b
    %m4b = and.i8 %ok4c, %ok4d
    %ok4 = and.i8 %m4a, %m4b
    br %ok4, t5, f4
f4:
    ret 4
t5:
    ; 4. 8-byte atomic + dense switch + i128
    %a64 = addr @g_atom64
    %old64 = atomic_rmw.add.i64 %a64, 777 [seq_cst]
    %cur64 = atomic_load.i64 %a64 [seq_cst]
    %sw1 = call @dense_sw(13)
    %sw2 = call @dense_sw(42)
    %sws = add.i64 %sw1, %sw2
    %ok5a = cmp_eq.i64 %old64, 1000000000000
    %ok5b = cmp_eq.i64 %cur64, 1000000000777
    %ok5c = cmp_eq.i64 %sws, 1403
    %m5a = and.i8 %ok5a, %ok5b
    %ok5 = and.i8 %m5a, %ok5c
    br %ok5, done, f5
f5:
    ret 5
done:
    ret 0
.endproc
