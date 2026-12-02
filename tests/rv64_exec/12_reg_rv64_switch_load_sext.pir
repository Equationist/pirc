target "riscv64-unknown-elf"

// Regression test: RV64 Pass 2a-1 must inspect switch case block arguments before
// promoting load.i8 from lbu to lb (load_signed_ext).
func @switch_load_sext(%p: ptr, %tag: i32) -> i32 noinline nounwind {
.entry:
    %b = load.i8 %p, align 1
    %s = sext.i32 %b
    switch.i32 %tag, default .def(%s) [ 1 -> .case1(%b) ]

.case1(%x: i8):
    %z = zext.i32 %x
    ret %z

.def(%y: i32):
    ret %y
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %slot = alloca i8
    store.i8 -1, %slot, align 1
    %r1 = call @switch_load_sext(%slot, 1)
    %ok1 = cmp_eq.i32 %r1, 255
    br %ok1, .t2, .f1
.t2:
    %r2 = call @switch_load_sext(%slot, 0)
    %ok2 = cmp_eq.i32 %r2, -1
    br %ok2, .pass, .f2
.pass:
    ret 0
.f1:
    ret 1
.f2:
    ret 2
}
