; Regression: positive and negative symbol offsets in addr / load operands.
.target "pic16-unknown-elf"

.rodata @arr, align 2
    .i16 11, 22, 33, 44
.enddata

.proc @read_pos_addr () : i16, nounwind, noinline
entry:
    %p = addr @arr + 4
    %v = load.i16 %p, align 2
    ret %v
.endproc

.proc @read_pos_load () : i16, nounwind, noinline
entry:
    %v = load.i16 @arr + 6, align 2
    ret %v
.endproc

.proc @read_neg_addr () : i16, nounwind, noinline
entry:
    %p = addr @arr - 2
    %q = ptr_add.i32 %p, 6
    %v = load.i16 %q, align 2
    ret %v
.endproc

.proc @read_pos_then_neg () : i16, nounwind, noinline
entry:
    %p = addr @arr + 6
    %q = ptr_add.i32 %p, -4
    %v = load.i16 %q, align 2
    ret %v
.endproc

.proc @main () : i32, nounwind
entry:
    %a = call @read_pos_addr()
    %b = call @read_pos_load()
    %c = call @read_neg_addr()
    %d = call @read_pos_then_neg()
    %s0 = add.i16 %a, %b
    %s1 = add.i16 %s0, %c
    %s2 = add.i16 %s1, %d
    %r = zext.i32 %s2
    ret %r
.endproc
