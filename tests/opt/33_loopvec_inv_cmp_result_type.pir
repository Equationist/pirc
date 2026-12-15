; OPT_LEVEL: -O2
; EXPECT_RET: 20
; Regression (OPT-11): auto-vectorizer must allocate hoisted loop-invariant
; scalar ops (e.g. cmp_eq) with their result type, not orig.ty.

.proc @f (%out: ptr noalias, %p: ptr noalias, %n: i64) : void, noinline
entry:
    jmp hdr(0)
hdr (%i: i64):
    %c = cmp_lt_s.i64 %i, %n
    br %c, body, exit
body:
    %x = load.i32 %p, align 4
    %flag = cmp_eq.i32 %x, 0
    %val = select.i32 %flag, 10, 20
    %off = shl.i64 %i, 2
    %dst = ptr_add.i64 %out, %off
    store.i32 %val, %dst, align 4
    %ni = add.i64 %i, 1
    jmp hdr(%ni)
exit:
    ret
.endproc

.proc export @main () : i32
entry:
    %arr = alloca array(32, i32), align 16
    %val = alloca i32, align 4
    store.i32 5, %val, align 4
    call @f(%arr, %val, 32)
    %r = load.i32 %arr, align 4
    ret %r
.endproc
