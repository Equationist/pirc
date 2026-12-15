.target "x86_64-unknown-linux-gnu"
.file 0, "src/sample.c"

.rodata @vtable, align 8
    .ptr @dispatch
.enddata
.rodata @vtable_off, section ".rodata.vt", align 8
    .ptr @vtable + 8
.enddata

.proc extern @abort () : void, cc "c", noreturn

.proc weak @dispatch (%tag: i32, %n: i64) : i32
entry:
    .loc 0, 10, 5
    %sp = stacksave
    %buf = alloca_dyn %n, align 16
    store.i8 1, %buf, align 1
    stackrestore %sp
    .loc 0, 15, 5
    switch.i32 %tag, bad
        .case 0, case0
        .case 1, case1
    .endswitch
case0:
    ret 100
case1:
    ret 200
bad:
    call @abort()
    unreachable
.endproc
