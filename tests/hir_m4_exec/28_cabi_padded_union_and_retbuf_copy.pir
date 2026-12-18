; MODE: HIR
; EXPECT_RET: 42
; Regression: C ABI register-packed byval/retbuf and small memmove expansion
; over padded <=16B structs and unions with uninitialized padding or inactive
; union payload bytes must preserve per-byte uninitialized tracking rather than
; spuriously trapping during packing/copying.
.target "aarch64-apple-darwin"

.type @Payload, union
    .field i64
    .field f64
    .field array(2, i32)
.endtype

; 16B tagged union: i32 tag @ 0..3, 4B padding @ 4..7, 8B payload @ 8..15.
.type @Tagged16, layout, size 16, align 8
    .at 0, i32
    .at 8, @Payload
.endtype

; 12B struct: i32 @ 0..3, i32 @ 4..7, i16 @ 8..9, 2B trailing padding @ 10..11.
.type @Padded12, layout, size 12, align 4
    .at 0, i32
    .at 4, i32
    .at 8, i16
.endtype

; 6B layout with 1B trailing padding @ 5 (exercises sub-word shift/or packing).
.type @Padded6, layout, size 6, align 1
    .at 0, i32
    .at 4, i8
.endtype

.proc @pass_tu (%out: retbuf(@Tagged16), %in: byval(@Tagged16)) : void, cc "c", nounwind
entry:
    %tp = field_ptr @Tagged16, %in, 0
    %tag = load.i32 %tp, align 4
    %is_val = cmp_eq.i32 %tag, 1
    br %is_val, active_i64, active_void
active_i64:
    %in_pay = field_ptr @Tagged16, %in, 1
    %in_i64 = field_ptr @Payload, %in_pay, 0
    %v = load.i64 %in_i64, align 8
    %v2 = add.i64 %v, 2
    %out_t = field_ptr @Tagged16, %out, 0
    %out_pay = field_ptr @Tagged16, %out, 1
    %out_i64 = field_ptr @Payload, %out_pay, 0
    store.i32 1, %out_t, align 4
    store.i64 %v2, %out_i64, align 8
    ret
active_void:
    ; Copy only via local uninit-payload Tagged16 (bytes 4..15 remain uninit).
    %tmp = alloca @Tagged16
    %tmp_t = field_ptr @Tagged16, %tmp, 0
    store.i32 3, %tmp_t, align 4
    memmove %out, %tmp, 16, align 8
    ret
.endproc

.proc @make_p12 (%out: retbuf(@Padded12), %a: i32, %b: i32, %c: i16) : void, cc "c", nounwind
entry:
    ; Construct in local alloca (trailing padding @ 10..11 is uninitialized)
    ; and memmove into retbuf (clobbers prologue memset at -O0 and expands to
    ; scalar load/store pairs via SROA at -O2/-O3).
    %loc = alloca @Padded12
    %p0 = field_ptr @Padded12, %loc, 0
    %p1 = field_ptr @Padded12, %loc, 1
    %p2 = field_ptr @Padded12, %loc, 2
    store.i32 %a, %p0, align 4
    store.i32 %b, %p1, align 4
    store.i16 %c, %p2, align 2
    memmove %out, %loc, 12, align 4
    ret
.endproc

.proc @sum_p12 (%s: byval(@Padded12)) : i32, cc "c", nounwind
entry:
    %p0 = field_ptr @Padded12, %s, 0
    %p1 = field_ptr @Padded12, %s, 1
    %p2 = field_ptr @Padded12, %s, 2
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i16 %p2, align 2
    %v2_32 = sext.i32 %v2
    %s1 = add.i32 %v0, %v1
    %s2 = add.i32 %s1, %v2_32
    ret %s2
.endproc

.proc @roundtrip_p6 (%out: retbuf(@Padded6), %in: byval(@Padded6)) : void, cc "c", nounwind
entry:
    %loc = alloca @Padded6
    %in0 = field_ptr @Padded6, %in, 0
    %in1 = field_ptr @Padded6, %in, 1
    %a = load.i32 %in0, align 1
    %b = load.i8 %in1, align 1
    %loc0 = field_ptr @Padded6, %loc, 0
    %loc1 = field_ptr @Padded6, %loc, 1
    store.i32 %a, %loc0, align 1
    store.i8 %b, %loc1, align 1
    memcpy %out, %loc, 6, align 1
    ret
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; 1. Tagged16 with active i64 variant (middle padding @ 4..7 uninit): 17 + 2 = 19
    %tu1 = alloca @Tagged16
    %tu1_t = field_ptr @Tagged16, %tu1, 0
    %tu1_p = field_ptr @Tagged16, %tu1, 1
    %tu1_i = field_ptr @Payload, %tu1_p, 0
    store.i32 1, %tu1_t, align 4
    store.i64 17, %tu1_i, align 8
    %tu1_out = alloca @Tagged16
    call @pass_tu(%tu1_out, %tu1)
    %r1_p = field_ptr @Tagged16, %tu1_out, 1
    %r1_i = field_ptr @Payload, %r1_p, 0
    %r1_64 = load.i64 %r1_i, align 8
    %r1 = trunc.i32 %r1_64

    ; 2. Tagged16 with void variant (bytes 4..15 completely uninit): returns tag 3
    %tu2 = alloca @Tagged16
    %tu2_t = field_ptr @Tagged16, %tu2, 0
    store.i32 0, %tu2_t, align 4
    %tu2_out = alloca @Tagged16
    call @pass_tu(%tu2_out, %tu2)
    %r2_t = field_ptr @Tagged16, %tu2_out, 0
    %r2 = load.i32 %r2_t, align 4

    ; 3. Padded12 constructed locally + memmove into retbuf + byval sum: 7 + 5 + 3 = 15
    %p12 = alloca @Padded12
    call @make_p12(%p12, 7, 5, 3)
    %r3 = call @sum_p12(%p12)

    ; 4. Padded6 with trailing pad byte 5: 4 + 1 = 5
    %p6_in = alloca @Padded6
    %p6_in0 = field_ptr @Padded6, %p6_in, 0
    %p6_in1 = field_ptr @Padded6, %p6_in, 1
    store.i32 4, %p6_in0, align 1
    store.i8 1, %p6_in1, align 1
    %p6_out = alloca @Padded6
    call @roundtrip_p6(%p6_out, %p6_in)
    %p6_o0 = field_ptr @Padded6, %p6_out, 0
    %p6_o1 = field_ptr @Padded6, %p6_out, 1
    %r4a = load.i32 %p6_o0, align 1
    %r4b8 = load.i8 %p6_o1, align 1
    %r4b = zext.i32 %r4b8
    %r4 = add.i32 %r4a, %r4b

    ; Sum: 19 + 3 + 15 + 5 = 42
    %s1 = add.i32 %r1, %r2
    %s2 = add.i32 %s1, %r3
    %s3 = add.i32 %s2, %r4
    ret %s3
.endproc
