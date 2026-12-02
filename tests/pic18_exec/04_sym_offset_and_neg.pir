// Regression: positive and negative symbol offsets in addr / load operands.
target "pic18-unknown-elf"

@arr = data align 2 { i16 11, i16 22, i16 33, i16 44 }

func @read_pos_addr() -> i16 noinline nounwind {
.entry:
    %p = addr @arr + 4
    %v = load.i16 %p, align 2
    ret %v
}

func @read_pos_load() -> i16 noinline nounwind {
.entry:
    %v = load.i16 @arr + 6, align 2
    ret %v
}

func @read_neg_addr() -> i16 noinline nounwind {
.entry:
    %p = addr @arr - 2
    %q = ptr_add.i32 %p, 6
    %v = load.i16 %q, align 2
    ret %v
}

func @read_pos_then_neg() -> i16 noinline nounwind {
.entry:
    %p = addr @arr + 6
    %q = ptr_add.i32 %p, -4
    %v = load.i16 %q, align 2
    ret %v
}

func @main() -> i32 nounwind {
.entry:
    %a = call @read_pos_addr()
    %b = call @read_pos_load()
    %c = call @read_neg_addr()
    %d = call @read_pos_then_neg()
    %s0 = add.i16 %a, %b [wrap]
    %s1 = add.i16 %s0, %c [wrap]
    %s2 = add.i16 %s1, %d [wrap]
    %r  = zext.i32 %s2
    ret %r
}
