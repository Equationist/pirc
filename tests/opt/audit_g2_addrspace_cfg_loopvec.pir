; OPT_LEVEL: -O3
; Regression: addrspace(N) global symbols in simplify_cfg try_sink_diamond_load
; and loop_vec (vectorize_loop, reduction_loop, u8_sad_loop) must preserve true
; symbol address spaces and pass LIR verification.

.target "x86_64-unknown-linux-gnu"

.rodata @g1, i32, addrspace 1
    .i32 1
.enddata
.rodata @g2, i32, addrspace 1
    .i32 2
.enddata
.rodata @ga, array(16, i32), addrspace 1, align 16
    .zero
.enddata
.rodata @gb, array(32, i8), addrspace 1, align 16
    .zero
.enddata
.rodata @gc, array(32, i8), addrspace 1, align 16
    .zero
.enddata

.proc export @diamond_as1 (%c: i8) : i32, cc "c"
entry:
    br %c, t, f
t:
    %vt = load.i32 @g1, align 4
    jmp m(%vt)
f:
    %vf = load.i32 @g2, align 4
    jmp m(%vf)
m (%r: i32):
    ret %r
.endproc

.proc export @loopvec_copy_as1 (%dst: ptr noalias, %n: i64) : void, cc "c"
entry:
    jmp hdr(0)
hdr (%iv: i64):
    %c = cmp_lt_s.i64 %iv, %n
    br %c, body, exit
body:
    %off = shl.i64 %iv, 2
    %ps = ptr_add.i64 @ga, %off
    %pd = ptr_add.i64 %dst, %off
    %v = load.i32 %ps, align 4
    store.i32 %v, %pd, align 4
    %iv1 = add.i64 %iv, 1
    jmp hdr(%iv1)
exit:
    ret
.endproc

.proc export @loopvec_red_as1 (%n: i64) : i32, cc "c"
entry:
    jmp hdr(0, 0)
hdr (%iv: i64, %acc: i32):
    %c = cmp_lt_s.i64 %iv, %n
    br %c, body, exit
body:
    %off = shl.i64 %iv, 2
    %ps = ptr_add.i64 @ga, %off
    %v = load.i32 %ps, align 4
    %acc1 = add.i32 %acc, %v
    %iv1 = add.i64 %iv, 1
    jmp hdr(%iv1, %acc1)
exit:
    ret %acc
.endproc

.proc export @loopvec_sad_as1 () : i32, cc "c"
entry:
    jmp hdr(0, 0)
hdr (%iv: i64, %acc: i32):
    %c = cmp_lt_s.i64 %iv, 32
    br %c, body, exit
body:
    %pa = ptr_add.i64 @gb, %iv
    %pb = ptr_add.i64 @gc, %iv
    %va = load.i8 %pa, align 1
    %vb = load.i8 %pb, align 1
    %ea = zext.i32 %va
    %eb = zext.i32 %vb
    %d = sub.i32 %ea, %eb
    %lt = cmp_lt_s.i32 %d, 0
    %nd = sub.i32 0, %d
    %ad = select.i32 %lt, %nd, %d
    %acc1 = add.i32 %acc, %ad
    %iv1 = add.i64 %iv, 1
    jmp hdr(%iv1, %acc1)
exit:
    ret %acc
.endproc
