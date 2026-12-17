; ARM Variants Exec Test 04: 1B/2B/4B/8B atomics (load/store/rmw/cmpxchg, subword offsets) & fences

.data @g_bytes, i32, align 4
    .i32 16909060
.enddata

.data @g_halves, i32, align 4
    .i32 305419896
.enddata

.data @g_word, i32, align 4
    .i32 100000
.enddata

.data @g_dword, i64, align 8
    .i64 10000000000
.enddata

.proc export @main () : i32, cc "c"
entry:
    ; 1. Word-aligned 4-byte word containing 4 distinct bytes: 0x01020304 (LE: [04, 03, 02, 01])
    ;    Exercise atomic 1B ops at byte offsets +0, +1, +2, +3 (critical for ARMv6 word-aligned ldrex/strex!)
    %pb = addr @g_bytes
    %pb0 = ptr_add.i32 %pb, 0
    %pb1 = ptr_add.i32 %pb, 1
    %pb2 = ptr_add.i32 %pb, 2
    %pb3 = ptr_add.i32 %pb, 3

    %o0 = atomic_rmw.add.i8 %pb0, 10 [seq_cst]
    %o1 = atomic_rmw.xor.i8 %pb1, 15 [acq_rel]
    %o2 = atomic_rmw.or.i8 %pb2, 16 [release]
    %o3 = atomic_rmw.sub.i8 %pb3, 1 [acquire]

    %z0 = zext.i32 %o0
    %z1 = zext.i32 %o1
    %z2 = zext.i32 %o2
    %z3 = zext.i32 %o3
    %ok_o0 = cmp_eq.i32 %z0, 4
    br %ok_o0, c_o1, fail(1)
c_o1:
    %ok_o1 = cmp_eq.i32 %z1, 3
    br %ok_o1, c_o2, fail(2)
c_o2:
    %ok_o2 = cmp_eq.i32 %z2, 2
    br %ok_o2, c_o3, fail(3)
c_o3:
    %ok_o3 = cmp_eq.i32 %z3, 1
    br %ok_o3, c_b_cas, fail(4)

c_b_cas:
    ; Byte 1 is now 3 ^ 15 = 12; test CAS fail then CAS succeed
    %cv1, %cs1 = atomic_cmpxchg.i8 %pb1, 99, 77 [seq_cst, acquire]
    %cs1i = zext.i32 %cs1
    %ok_f1 = cmp_eq.i32 %cs1i, 0
    br %ok_f1, c_b_cas2, fail(5)
c_b_cas2:
    %cv2, %cs2 = atomic_cmpxchg.i8 %pb1, 12, 55 [seq_cst, acquire]
    %cs2i = zext.i32 %cs2
    %ok_s2 = cmp_eq.i32 %cs2i, 1
    br %ok_s2, c_b_word, fail(6)
c_b_word:
    ; Expected bytes: [0]=14 (0x0E), [1]=55 (0x37), [2]=18 (0x12), [3]=0 (0x00) -> 0x0012370E = 1193742
    %w_bytes = atomic_load.i32 %pb [acquire]
    %ok_bw = cmp_eq.i32 %w_bytes, 1193742
    br %ok_bw, c_half, fail(7)

c_half:
    ; 2. 16-bit atomics at offsets +0 and +2 inside 0x12345678 (LE: [0]=0x5678, [2]=0x1234)
    %ph = addr @g_halves
    %ph0 = ptr_add.i32 %ph, 0
    %ph2 = ptr_add.i32 %ph, 2
    %oh0 = atomic_rmw.add.i16 %ph0, 256 [seq_cst]
    %oh2 = atomic_rmw.and.i16 %ph2, 4095 [seq_cst]
    %zh0 = zext.i32 %oh0
    %zh2 = zext.i32 %oh2
    %ok_h0 = cmp_eq.i32 %zh0, 22136
    br %ok_h0, c_h1, fail(8)
c_h1:
    %ok_h2 = cmp_eq.i32 %zh2, 4660
    br %ok_h2, c_h2, fail(9)
c_h2:
    ; [0] = 0x5778 = 22392, [2] = 0x0234 = 564
    %chv, %chs = atomic_cmpxchg.i16 %ph2, 564, 4369 [seq_cst, seq_cst]
    %chsi = zext.i32 %chs
    %ok_hc = cmp_eq.i32 %chsi, 1
    br %ok_hc, c_h3, fail(10)
c_h3:
    ; Verify [0] wasn't clobbered and [2] is 0x1111 -> 0x11115778 = 286349176
    %lh0 = atomic_load.i16 %ph0 [acquire]
    %zlh0 = zext.i32 %lh0
    %ok_hl0 = cmp_eq.i32 %zlh0, 22392
    br %ok_hl0, c_h4, fail(11)
c_h4:
    atomic_store.i16 8738, %ph0 [release]
    %wh = atomic_load.i32 %ph [seq_cst]
    ; 0x11112222 = 286335522
    %ok_hw = cmp_eq.i32 %wh, 286335522
    br %ok_hw, c_w32, fail(12)

c_w32:
    ; 3. 32-bit atomics (load/store/xchg/add/cmpxchg) + fences
    %pw = addr @g_word
    fence [acquire]
    %ow = atomic_rmw.add.i32 %pw, 50000 [seq_cst]
    %ok_w1 = cmp_eq.i32 %ow, 100000
    br %ok_w1, c_w2, fail(13)
c_w2:
    %xw = atomic_rmw.xchg.i32 %pw, 250000 [acq_rel]
    %ok_w2 = cmp_eq.i32 %xw, 150000
    br %ok_w2, c_w3, fail(14)
c_w3:
    %cwv, %cws = atomic_cmpxchg.i32 %pw, 250000, 350000 [seq_cst, acquire]
    %cwsi = zext.i32 %cws
    %ok_w3 = cmp_eq.i32 %cwsi, 1
    br %ok_w3, c_w4, fail(15)
c_w4:
    fence [release]
    atomic_store.i32 450000, %pw [release]
    fence [seq_cst]
    %lw = atomic_load.i32 %pw [acquire]
    %ok_w4 = cmp_eq.i32 %lw, 450000
    br %ok_w4, c_w64, fail(16)

c_w64:
    ; 4. 64-bit atomics
    %pd = addr @g_dword
    %od = atomic_rmw.add.i64 %pd, 5000000000 [seq_cst]
    %ok_d1 = cmp_eq.i64 %od, 10000000000
    br %ok_d1, c_d2, fail(17)
c_d2:
    %cdv, %cds = atomic_cmpxchg.i64 %pd, 15000000000, 25000000000 [seq_cst, seq_cst]
    %cdsi = zext.i32 %cds
    %ok_d2 = cmp_eq.i32 %cdsi, 1
    br %ok_d2, c_d3, fail(18)
c_d3:
    %ld = atomic_load.i64 %pd [seq_cst]
    %ok_d3 = cmp_eq.i64 %ld, 25000000000
    br %ok_d3, ok, fail(19)

ok:
    ret 0
fail (%c: i32):
    ret %c
.endproc
