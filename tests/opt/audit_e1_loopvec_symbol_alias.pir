; OPT_LEVEL: -O2
; EXPECT_RET: 16
; Regression: loop vectorizer must resolve symbol aliases before classifying
; global pointer independence (a[i+1] = a[i] + 1 via @b = alias @a).

.data @a, array(17, i32), align 16
    .zero
.enddata

.alias @b, @a

.proc export @main () : i32, cc "c"
entry:
    %a = addr @a
    %b = addr @b
    %d = ptr_add.i64 %b, 4
    jmp loop(0)
loop (%i: i64):
    %more = cmp_lt_s.i64 %i, 16
    br %more, body, exit
body:
    %off = shl.i64 %i, 2
    %p = ptr_add.i64 %a, %off
    %v = load.i32 %p, align 4
    %w = add.i32 %v, 1
    %q = ptr_add.i64 %d, %off
    store.i32 %w, %q, align 4
    %next = add.i64 %i, 1
    jmp loop(%next)
exit:
    %last = ptr_add.i64 %a, 64
    %r = load.i32 %last, align 4
    ret %r
.endproc
