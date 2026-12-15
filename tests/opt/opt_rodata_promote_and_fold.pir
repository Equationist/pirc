; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: .rodata @cfg
; EXPECT_LIR_CONTAINS: .data @mut_val
; EXPECT_RET: 42
; Tests internal .data -> .rodata promotion, GVN constant rodata scalar load folding,
; and non-null defined global comparison folding, while preserving mutated internal .data.

.data @cfg, align 4
    .i32 10
    .i32 20
.enddata

.data @mut_val, align 4
    .i32 5
.enddata

.proc @helper (%p: ptr) : i32, cc "c"
entry:
    %nn = cmp_ne.ptr %p, 0
    br %nn, has_p, no_p
has_p:
    %v0 = load.i32 %p, align 4
    %p1 = ptr_add.i64 %p, 4
    %v1 = load.i32 %p1, align 4
    %s = add.i32 %v0, %v1
    ret %s
no_p:
    ret 0
.endproc

.proc @bump_mut () : void, cc "c", noinline
entry:
    %pm = addr @mut_val
    %cur = load.i32 %pm, align 4
    %nxt = add.i32 %cur, 7
    store.i32 %nxt, %pm, align 4
    ret
.endproc

.proc export @main () : i32, cc "c"
entry:
    %pc = addr @cfg
    %a = call @helper(%pc)
    call @bump_mut()
    %pm = addr @mut_val
    %b = load.i32 %pm, align 4
    %r = add.i32 %a, %b
    ret %r
.endproc
