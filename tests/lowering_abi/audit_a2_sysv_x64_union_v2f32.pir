; MODE: HIR
; Regression for Audit A2: SysV x64 union { v2f32; f32 } must NOT truncate to f32,
; and macOS x86_64 large align-32 array must not hang in O(array_len).
; EXPECT_SIG: @take_u (f64) : f64
; EXPECT_SIG: @take_huge (ptr byval_size 8000032 byval_align 16) : i32
; EXPECT_LIR_FORBIDS: byval
.target "x86_64-apple-darwin"

.type @U, union
    .field v2f32
    .field f32
.endtype
.type @Huge, struct
    .field v8f32
    .field array(8000000, i8)
.endtype

.proc export @take_u (%out: retbuf(@U), %in: byval(@U)) : void, cc "c", nounwind
entry:
    %p = field_ptr @U, %in, 0
    %v = load.v2f32 %p, align 8
    %q = field_ptr @U, %out, 0
    store.v2f32 %v, %q, align 8
    ret
.endproc

.proc export @take_huge (%h: byval(@Huge)) : i32, cc "c", nounwind
entry:
    %p = field_ptr @Huge, %h, 1
    %b = load.i8 %p, align 1
    %r = zext.i32 %b
    ret %r
.endproc
