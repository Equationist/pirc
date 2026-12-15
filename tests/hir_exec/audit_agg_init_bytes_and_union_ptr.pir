; MODE: HIR
; EXPECT_RET: 42
; Regression (Audit Issues 05 & 06):
; - Multi-item i8 array initializers (.bytes "AB", 0; .ascii "A", "B"; .bytes 65, 66, 0;
;   .bytes 65, "BC", 0)
; - Structs { array(3, i8), i32 }, { array(8, i8), i8 }, and { array(4, i8), array(4, i8) }
;   preserving per-directive boundaries without field swallowing
; - Union { i32, ptr } initialized with .ptr null, .ptr 42, and .ptr @sym

.target "x86_64-unknown-linux-gnu"

.type @Arr3, array, 3, i8
.type @Arr4, array, 4, i8

.type @WithStr, struct
    .field array(3, i8)
    .field i32
.endtype

.type @StrAndByte, struct
    .field array(8, i8)
    .field i8
.endtype

.type @TwoStrs, struct
    .field array(4, i8)
    .field array(4, i8)
.endtype

.type @IntOrPtr, union
    .field i32
    .field ptr
.endtype

.data @s_bytes_nul, @Arr3, align 1
    .bytes "AB", 0
.enddata

.data @s_ascii_two, @Arr4, align 1
    .ascii "A", "B"
.enddata

.data @s_byte_ints, @Arr3, align 1
    .bytes 65, 66, 0
.enddata

.data @s_mixed_bytes, @Arr4, align 1
    .bytes 65, "BC", 0
.enddata

.data @s_nested, @WithStr, align 4
    .bytes "AB"
    .i32 42
.enddata

.data @s_str_and_byte, @StrAndByte, align 1
    .bytes "AB"
    .i8 42
.enddata

.data @s_two_strs, @TwoStrs, align 1
    .bytes "AB"
    .bytes "CD"
.enddata

.data @target_val, i32, align 4
    .i32 17
.enddata

.data @u_null, @IntOrPtr, align 8
    .ptr null
.enddata

.data @u_intptr, @IntOrPtr, align 8
    .ptr 42
.enddata

.data @u_reloc, @IntOrPtr, align 8
    .ptr @target_val
.enddata

; Bug G1: typed i128 scalar global & untyped .i128 global items
.rodata @g_i128_typed, i128, align 16
    .i128 -1
.enddata

.rodata @g_i128_untyped, align 16
    .i128 0x0102030405060708090a0b0c0d0e0f10
.enddata

.rodata @g_i128_neg_untyped, align 16
    .i128 -0x10000000000000000
.enddata

; Bug G2: empty .bytes "" rodata global must have distinct address from next rodata global
.rodata @empty_ro, align 1
    .bytes ""
.enddata

.rodata @next_ro, align 1
    .bytes "A"
.enddata

.proc export @main () : i32, cc "c", nounwind
entry:
    ; Check @s_bytes_nul == {'A', 'B', 0}
    %p1 = addr @s_bytes_nul
    %a0 = load.i8 %p1, align 1
    %p1_1 = ptr_add.i64 %p1, 1
    %a1 = load.i8 %p1_1, align 1
    %p1_2 = ptr_add.i64 %p1, 2
    %a2 = load.i8 %p1_2, align 1
    %ok_a0 = cmp_eq.i8 %a0, 65
    %ok_a1 = cmp_eq.i8 %a1, 66
    %ok_a2 = cmp_eq.i8 %a2, 0
    %ok1 = and.i8 %ok_a0, %ok_a1
    %ok1b = and.i8 %ok1, %ok_a2
    br %ok1b, check_ascii, fail

check_ascii:
    ; Check @s_ascii_two == {'A', 'B', 0, 0}
    %p2 = addr @s_ascii_two
    %b0 = load.i8 %p2, align 1
    %p2_1 = ptr_add.i64 %p2, 1
    %b1 = load.i8 %p2_1, align 1
    %p2_2 = ptr_add.i64 %p2, 2
    %b2 = load.i8 %p2_2, align 1
    %p2_3 = ptr_add.i64 %p2, 3
    %b3 = load.i8 %p2_3, align 1
    %ok_b0 = cmp_eq.i8 %b0, 65
    %ok_b1 = cmp_eq.i8 %b1, 66
    %ok_b2 = cmp_eq.i8 %b2, 0
    %ok_b3 = cmp_eq.i8 %b3, 0
    %ok2a = and.i8 %ok_b0, %ok_b1
    %ok2b = and.i8 %ok_b2, %ok_b3
    %ok2 = and.i8 %ok2a, %ok2b
    br %ok2, check_byte_ints, fail

check_byte_ints:
    ; Check @s_byte_ints == {65, 66, 0} and @s_mixed_bytes == {'A', 'B', 'C', 0}
    %p3 = addr @s_byte_ints
    %c0 = load.i8 %p3, align 1
    %p3_1 = ptr_add.i64 %p3, 1
    %c1 = load.i8 %p3_1, align 1
    %p3_2 = ptr_add.i64 %p3, 2
    %c2 = load.i8 %p3_2, align 1
    %pm = addr @s_mixed_bytes
    %m0 = load.i8 %pm, align 1
    %pm_1 = ptr_add.i64 %pm, 1
    %m1 = load.i8 %pm_1, align 1
    %pm_2 = ptr_add.i64 %pm, 2
    %m2 = load.i8 %pm_2, align 1
    %pm_3 = ptr_add.i64 %pm, 3
    %m3 = load.i8 %pm_3, align 1
    %ok_c0 = cmp_eq.i8 %c0, 65
    %ok_c1 = cmp_eq.i8 %c1, 66
    %ok_c2 = cmp_eq.i8 %c2, 0
    %ok_m0 = cmp_eq.i8 %m0, 65
    %ok_m1 = cmp_eq.i8 %m1, 66
    %ok_m2 = cmp_eq.i8 %m2, 67
    %ok_m3 = cmp_eq.i8 %m3, 0
    %ok3a = and.i8 %ok_c0, %ok_c1
    %ok3b = and.i8 %ok_c2, %ok_m0
    %ok3c = and.i8 %ok_m1, %ok_m2
    %ok3d = and.i8 %ok3a, %ok3b
    %ok3e = and.i8 %ok3c, %ok_m3
    %ok3 = and.i8 %ok3d, %ok3e
    br %ok3, check_nested, fail

check_nested:
    ; Check @s_nested == {{'A', 'B', 0}, 42}
    %pn = addr @s_nested
    %pf0 = field_ptr @WithStr, %pn, 0
    %pf1 = field_ptr @WithStr, %pn, 1
    %n0 = load.i8 %pf0, align 1
    %pf0_1 = ptr_add.i64 %pf0, 1
    %n1 = load.i8 %pf0_1, align 1
    %pf0_2 = ptr_add.i64 %pf0, 2
    %n2 = load.i8 %pf0_2, align 1
    %nv = load.i32 %pf1, align 4
    %ok_n0 = cmp_eq.i8 %n0, 65
    %ok_n1 = cmp_eq.i8 %n1, 66
    %ok_n2 = cmp_eq.i8 %n2, 0
    %ok_nv = cmp_eq.i32 %nv, 42
    %ok4a = and.i8 %ok_n0, %ok_n1
    %ok4b = and.i8 %ok_n2, %ok_nv
    %ok4 = and.i8 %ok4a, %ok4b
    br %ok4, check_str_and_byte, fail

check_str_and_byte:
    ; Check @s_str_and_byte == {{'A','B',0,0,0,0,0,0}, 42}
    %psb = addr @s_str_and_byte
    %sb_f0 = field_ptr @StrAndByte, %psb, 0
    %sb_f1 = field_ptr @StrAndByte, %psb, 1
    %sb0 = load.i8 %sb_f0, align 1
    %sb_p1 = ptr_add.i64 %sb_f0, 1
    %sb1 = load.i8 %sb_p1, align 1
    %sb_p2 = ptr_add.i64 %sb_f0, 2
    %sb2 = load.i8 %sb_p2, align 1
    %sb_p7 = ptr_add.i64 %sb_f0, 7
    %sb7 = load.i8 %sb_p7, align 1
    %sb_tail = load.i8 %sb_f1, align 1
    %ok_sb0 = cmp_eq.i8 %sb0, 65
    %ok_sb1 = cmp_eq.i8 %sb1, 66
    %ok_sb2 = cmp_eq.i8 %sb2, 0
    %ok_sb7 = cmp_eq.i8 %sb7, 0
    %ok_sbt = cmp_eq.i8 %sb_tail, 42
    %ok_sba = and.i8 %ok_sb0, %ok_sb1
    %ok_sbb = and.i8 %ok_sb2, %ok_sb7
    %ok_sbc = and.i8 %ok_sba, %ok_sbb
    %ok_sb = and.i8 %ok_sbc, %ok_sbt
    br %ok_sb, check_two_strs, fail

check_two_strs:
    ; Check @s_two_strs == {{'A','B',0,0}, {'C','D',0,0}}
    %pts = addr @s_two_strs
    %ts_f0 = field_ptr @TwoStrs, %pts, 0
    %ts_f1 = field_ptr @TwoStrs, %pts, 1
    %ts00 = load.i8 %ts_f0, align 1
    %ts_f0_1 = ptr_add.i64 %ts_f0, 1
    %ts01 = load.i8 %ts_f0_1, align 1
    %ts_f0_2 = ptr_add.i64 %ts_f0, 2
    %ts02 = load.i8 %ts_f0_2, align 1
    %ts10 = load.i8 %ts_f1, align 1
    %ts_f1_1 = ptr_add.i64 %ts_f1, 1
    %ts11 = load.i8 %ts_f1_1, align 1
    %ts_f1_2 = ptr_add.i64 %ts_f1, 2
    %ts12 = load.i8 %ts_f1_2, align 1
    %ok_ts00 = cmp_eq.i8 %ts00, 65
    %ok_ts01 = cmp_eq.i8 %ts01, 66
    %ok_ts02 = cmp_eq.i8 %ts02, 0
    %ok_ts10 = cmp_eq.i8 %ts10, 67
    %ok_ts11 = cmp_eq.i8 %ts11, 68
    %ok_ts12 = cmp_eq.i8 %ts12, 0
    %ok_tsa = and.i8 %ok_ts00, %ok_ts01
    %ok_tsb = and.i8 %ok_ts02, %ok_ts10
    %ok_tsc = and.i8 %ok_ts11, %ok_ts12
    %ok_tsd = and.i8 %ok_tsa, %ok_tsb
    %ok_ts = and.i8 %ok_tsd, %ok_tsc
    br %ok_ts, check_unions, fail

check_unions:
    ; Check @u_null -> ptrtoint == 0
    %pu0 = addr @u_null
    %pu0_f = field_ptr @IntOrPtr, %pu0, 1
    %up0 = load.ptr %pu0_f, align 8
    %ui0 = ptrtoint.i64 %up0
    %ok_u0 = cmp_eq.i64 %ui0, 0
    br %ok_u0, check_u42, fail

check_u42:
    ; Check @u_intptr -> ptrtoint == 42
    %pu1 = addr @u_intptr
    %pu1_f = field_ptr @IntOrPtr, %pu1, 1
    %up1 = load.ptr %pu1_f, align 8
    %ui1 = ptrtoint.i64 %up1
    %ok_u1 = cmp_eq.i64 %ui1, 42
    br %ok_u1, check_ureloc, fail

check_ureloc:
    ; Check @u_reloc -> *ptr == 17
    %pu2 = addr @u_reloc
    %pu2_f = field_ptr @IntOrPtr, %pu2, 1
    %up2 = load.ptr %pu2_f, align 8
    %tv = load.i32 %up2, align 4
    %ok_u2 = cmp_eq.i32 %tv, 17
    br %ok_u2, check_i128_globals, fail

check_i128_globals:
    ; Bug G1: typed i128 (-1) -> lo == -1, hi == -1
    %pi0 = addr @g_i128_typed
    %i0_lo = load.i64 %pi0, align 8
    %pi0_hi = ptr_add.i64 %pi0, 8
    %i0_hi = load.i64 %pi0_hi, align 8
    %ok_i0a = cmp_eq.i64 %i0_lo, -1
    %ok_i0b = cmp_eq.i64 %i0_hi, -1
    ; Untyped .i128 (0x0102030405060708090a0b0c0d0e0f10) -> lo == 0x090a..., hi == 0x0102...
    %pi1 = addr @g_i128_untyped
    %i1_lo = load.i64 %pi1, align 8
    %pi1_hi = ptr_add.i64 %pi1, 8
    %i1_hi = load.i64 %pi1_hi, align 8
    %ok_i1a = cmp_eq.i64 %i1_lo, 0x090a0b0c0d0e0f10
    %ok_i1b = cmp_eq.i64 %i1_hi, 0x0102030405060708
    ; Untyped .i128 (-2^64) -> lo == 0, hi == -1
    %pi2 = addr @g_i128_neg_untyped
    %i2_lo = load.i64 %pi2, align 8
    %pi2_hi = ptr_add.i64 %pi2, 8
    %i2_hi = load.i64 %pi2_hi, align 8
    %ok_i2a = cmp_eq.i64 %i2_lo, 0
    %ok_i2b = cmp_eq.i64 %i2_hi, -1
    %ok_ia = and.i8 %ok_i0a, %ok_i0b
    %ok_ib = and.i8 %ok_i1a, %ok_i1b
    %ok_ic = and.i8 %ok_i2a, %ok_i2b
    %ok_id = and.i8 %ok_ia, %ok_ib
    %ok_i = and.i8 %ok_id, %ok_ic
    br %ok_i, check_empty_rodata, fail

check_empty_rodata:
    ; Bug G2: @empty_ro and @next_ro must have distinct addresses
    %pe = addr @empty_ro
    %pnx = addr @next_ro
    %ok_ne = cmp_ne.ptr %pe, %pnx
    %nx_ch = load.i8 %pnx, align 1
    %ok_ch = cmp_eq.i8 %nx_ch, 65
    %ok_ro = and.i8 %ok_ne, %ok_ch
    br %ok_ro, ok_exit, fail

ok_exit:
    ret 42

fail:
    ret 1
.endproc
