; Phase 6B LoongArch64 test:
;   Exercises alsl.w / alsl.d shifted-add fusion (add(a, shl(b, 1..4)) and
;   ptr_add.i64(base, shl(idx, 1..4))).

.proc @la64_alsl_mix (%a: i64, %b: i64, %w1: i32, %w2: i32) : i64, noinline
entry:
    %s1 = shl.i64 %b, 1
    %r1 = add.i64 %a, %s1
    %s2 = shl.i64 %r1, 2
    %r2 = add.i64 %b, %s2
    %s3 = shl.i64 %r2, 3
    %r3 = add.i64 %a, %s3
    %s4 = shl.i64 %r3, 4
    %r4 = add.i64 %b, %s4
    %ws1 = shl.i32 %w2, 2
    %wr1 = add.i32 %w1, %ws1
    %ws2 = shl.i32 %wr1, 3
    %wr2 = add.i32 %w2, %ws2
    %we = sext.i64 %wr2
    %res = xor.i64 %r4, %we
    ret %res
.endproc

.proc @la64_ptr_alsl (%p: ptr, %idx: i64) : i64, noinline
entry:
    %off = shl.i64 %idx, 3
    %q = ptr_add.i64 %p, %off
    %v = load.i64 %q, align 8
    ret %v
.endproc

.proc export @main () : i32
entry:
    %arr = alloca.ptr 32, align 8
    store.i64 111111111, %arr, align 8
    %p1 = ptr_add.i64 %arr, 8
    store.i64 222222222, %p1, align 8
    %p2 = ptr_add.i64 %arr, 16
    store.i64 333333333, %p2, align 8
    %p3 = ptr_add.i64 %arr, 24
    store.i64 444444444, %p3, align 8

    %v0 = call @la64_alsl_mix(13: i64, 29: i64, 7: i32, -5: i32)
    %v1 = call @la64_ptr_alsl(%arr, 2: i64)
    %v2 = call @la64_ptr_alsl(%arr, 3: i64)
    %mix = xor.i64 %v0, %v1
    %mix2 = add.i64 %mix, %v2
    %t = trunc.i32 %mix2
    %retv = and.i32 %t, 127
    ret %retv
.endproc
