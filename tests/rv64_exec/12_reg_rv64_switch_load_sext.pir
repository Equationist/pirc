.target "riscv64-unknown-elf"

.proc @switch_load_sext (%p: ptr, %tag: i32) : i32, nounwind, noinline
entry:
    %b = load.i8 %p, align 1
    %s = sext.i32 %b
    switch.i32 %tag, def(%s)
        .case 1, case1(%b)
    .endswitch
case1 (%x: i8):
    %z = zext.i32 %x
    ret %z
def (%y: i32):
    ret %y
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %slot = alloca i8
    store.i8 -1, %slot, align 1
    %r1 = call @switch_load_sext(%slot, 1)
    %ok1 = cmp_eq.i32 %r1, 255
    br %ok1, t2, f1
t2:
    %r2 = call @switch_load_sext(%slot, 0)
    %ok2 = cmp_eq.i32 %r2, -1
    br %ok2, pass, f2
pass:
    ret 0
f1:
    ret 1
f2:
    ret 2
.endproc
