; MODE: LIR
; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_IN_LOOP: load.i32
; Regression (B2): licm_ptr_is_deref_safe must enforce required alignment
; (including natural type alignment when align == 0) against global/alloca
; alignment and constant offset before speculatively hoisting conditional loads.

.target "aarch64-apple-darwin"

.data @g_align1, array(16, i8), align 1
    .zero
.enddata
.data @g_align4, array(16, i8), align 4
    .zero
.enddata

.proc @unaligned_global_loop (%n: i32, %do_load: i8) : i32, nounwind, noinline
entry:
    jmp loop(0, 0)
loop (%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, exit(%acc), body
body:
    %c32 = zext.i32 %do_load
    %do_it = cmp_lt_s.i32 %i, %c32
    br %do_it, load_blk, skip_blk
load_blk:
    %v = load.i32 @g_align1, align 4
    %a1 = add.i32 %acc, %v
    jmp latch(%a1)
skip_blk:
    jmp latch(%acc)
latch (%an: i32):
    %i1 = add.i32 %i, 1
    jmp loop(%i1, %an)
exit (%res: i32):
    ret %res
.endproc

.proc @unaligned_offset_loop (%n: i32, %do_load: i8) : i32, nounwind, noinline
entry:
    %p = ptr_add.i64 @g_align4, 1
    jmp loop(0, 0)
loop (%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, exit(%acc), body
body:
    %c32 = zext.i32 %do_load
    %do_it = cmp_lt_s.i32 %i, %c32
    br %do_it, load_blk, skip_blk
load_blk:
    %v = load.i32 %p, align 4
    %a1 = add.i32 %acc, %v
    jmp latch(%a1)
skip_blk:
    jmp latch(%acc)
latch (%an: i32):
    %i1 = add.i32 %i, 1
    jmp loop(%i1, %an)
exit (%res: i32):
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @unaligned_global_loop(4, 0)
    %r2 = call @unaligned_offset_loop(4, 0)
    %s = add.i32 %r1, %r2
    ret %s
.endproc
