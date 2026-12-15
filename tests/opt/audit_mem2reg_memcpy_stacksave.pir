; OPT_LEVEL: -O2
; EXPECT_RET: 42
; EXPECT_LIR_FORBIDS: load.i64
; EXPECT_LIR_FORBIDS: store.i64
; EXPECT_LIR_FORBIDS: call @memcpy
; Regression (Audit Issue 04): mem2reg memcpy scalarization must preserve `ptr`
; type (and stacksave token provenance) instead of turning pointer-slot copies
; into load.i64/store.i64.

.target "x86_64-unknown-linux-gnu"

.type @Pair, struct
    .field i64
    .field ptr
.endtype

.proc @copy_token_same_block () : i32, nounwind, noinline
entry:
    %slot1 = alloca.ptr 8, align 8
    %slot2 = alloca.ptr 8, align 8
    %a = stacksave
    %dyn = alloca_dyn 64, align 16
    store.i32 20, %dyn, align 4
    %v = load.i32 %dyn, align 4
    store.ptr %a, %slot1, align 8
    memcpy %slot2, %slot1, 8, align 8
    %b = load.ptr %slot2, align 8
    stackrestore %b
    ret %v
.endproc

.proc @copy_token_cross_block (%cond: i8) : i32, nounwind, noinline
entry:
    %slot1 = alloca.ptr 8, align 8
    %slot2 = alloca.ptr 8, align 8
    %a = stacksave
    %dyn = alloca_dyn 32, align 16
    store.i32 10, %dyn, align 4
    %v = load.i32 %dyn, align 4
    store.ptr %a, %slot1, align 8
    br %cond, do_copy, bail
do_copy:
    memcpy %slot2, %slot1, 8, align 8
    %b = load.ptr %slot2, align 8
    stackrestore %b
    ret %v
bail:
    stackrestore %a
    ret 0
.endproc

.proc @copy_mixed_struct () : i32, nounwind, noinline
entry:
    %s1 = alloca @Pair, align 8
    %s2 = alloca @Pair, align 8
    %a = stacksave
    %dyn = alloca_dyn 48, align 16
    store.i32 12, %dyn, align 4
    %v = load.i32 %dyn, align 4
    %f1_0 = field_ptr @Pair, %s1, 0
    %f1_1 = field_ptr @Pair, %s1, 1
    store.i64 12, %f1_0, align 8
    store.ptr %a, %f1_1, align 8
    memcpy %s2, %s1, 16, align 8
    %f2_0 = field_ptr @Pair, %s2, 0
    %f2_1 = field_ptr @Pair, %s2, 1
    %k = load.i64 %f2_0, align 8
    %b = load.ptr %f2_1, align 8
    stackrestore %b
    %k32 = trunc.i32 %k
    %eq = cmp_eq.i32 %k32, %v
    %res = select.i32 %eq, %v, 0
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @copy_token_same_block()
    %r2 = call @copy_token_cross_block(1)
    %r3 = call @copy_mixed_struct()
    %s1 = add.i32 %r1, %r2
    %s2 = add.i32 %s1, %r3
    ret %s2
.endproc
