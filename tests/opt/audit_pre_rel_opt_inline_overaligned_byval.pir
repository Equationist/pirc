; OPT_LEVEL: -O2
; EXPECT_RET: 42
; EXPECT_LIR_CONTAINS: call @read_big_aligned
; EXPECT_LIR_FORBIDS: alloca.ptr 64, align 64
; Regression (pre-release B1): inliner must not inline a callee with an
; over-aligned byval parameter (align > pir_target_max_native_alloca_align),
; which would emit an unlegalized over-aligned alloca.ptr after lowering.
.target "x86_64-apple-darwin"

.type @BigAligned, struct, align 64
    .field i64
    .field i64
    .field i64
    .field i64
    .field i64
    .field i64
    .field i64
    .field i64
.endtype

.proc @read_big_aligned (%s: byval(@BigAligned)) : i64, cc "c", nounwind, inline
entry:
    %fp = field_ptr @BigAligned, %s, 0
    %v = load.i64 %fp, align 8
    ret %v
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %buf = alloca @BigAligned, align 64
    %p0 = field_ptr @BigAligned, %buf, 0
    store.i64 42, %p0, align 8
    %r = call @read_big_aligned(%buf: byval(@BigAligned))
    %r32 = trunc.i32 %r
    ret %r32
.endproc
