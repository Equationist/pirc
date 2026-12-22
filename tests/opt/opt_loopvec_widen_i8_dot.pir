; OPT_LEVEL: -O3
; EXPECT_LIR_CONTAINS: mul.v8i16
; EXPECT_RET: 0
; Tests widening i8*i8 -> v8i16 -> 2x v4i32 (signed and unsigned) dot-product
; reduction vectorization, including exact extreme values (-128*-128 and 255*255).

.target "aarch64-apple-darwin"

.proc @dot_i8 (%a: ptr noalias, %b: ptr noalias, %n: i64) : i32, cc "c", noinline
entry:
    jmp hdr(0, 0)
hdr (%i: i64, %acc: i32):
    %c = cmp_lt_s.i64 %i, %n
    br %c, body, done
body:
    %pa = ptr_add.i64 %a, %i
    %pb = ptr_add.i64 %b, %i
    %va = load.i8 %pa, align 1
    %vb = load.i8 %pb, align 1
    %sa = sext.i32 %va
    %sb = sext.i32 %vb
    %p  = mul.i32 %sa, %sb [unsafe_s]
    %na = add.i32 %acc, %p
    %ni = add.i64 %i, 1
    jmp hdr(%ni, %na)
done:
    ret %acc
.endproc

.proc @dot_u8 (%a: ptr noalias, %b: ptr noalias, %n: i64) : i32, cc "c", noinline
entry:
    jmp hdr(0, 0)
hdr (%i: i64, %acc: i32):
    %c = cmp_lt_s.i64 %i, %n
    br %c, body, done
body:
    %pa = ptr_add.i64 %a, %i
    %pb = ptr_add.i64 %b, %i
    %va = load.i8 %pa, align 1
    %vb = load.i8 %pb, align 1
    %za = zext.i32 %va
    %zb = zext.i32 %vb
    %p  = mul.i32 %za, %zb
    %na = add.i32 %acc, %p
    %ni = add.i64 %i, 1
    jmp hdr(%ni, %na)
done:
    ret %acc
.endproc

.proc export @main () : i32, cc "c"
entry:
    %a = alloca.ptr 16, align 8
    %b = alloca.ptr 16, align 8
    jmp init(0)
init (%i: i64):
    %c = cmp_lt_s.i64 %i, 16
    br %c, ibody, idone
ibody:
    %pa = ptr_add.i64 %a, %i
    %pb = ptr_add.i64 %b, %i
    ; Fill with -128 (0x80) and 255 (0xFF) pattern
    %is0 = cmp_eq.i64 %i, 0
    %v0  = select.i8 %is0, -128, -1
    store.i8 %v0, %pa, align 1
    store.i8 %v0, %pb, align 1
    %ni = add.i64 %i, 1
    jmp init(%ni)
idone:
    ; Signed: (-128)*(-128) + 15*(-1)*(-1) = 16384 + 15 = 16399
    %rs = call @dot_i8(%a, %b, 16)
    ; Unsigned: 128*128 + 15*255*255 = 16384 + 975375 = 991759
    %ru = call @dot_u8(%a, %b, 16)
    %ok1 = cmp_eq.i32 %rs, 16399
    %ok2 = cmp_eq.i32 %ru, 991759
    %all = and.i8 %ok1, %ok2
    %retv = select.i32 %all, 0, 1
    ret %retv
.endproc
