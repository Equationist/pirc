// Regression B7b [HIGH-2, MEDIUM-2, MEDIUM-3]:
//   - pic_isel pir_isel_collect_call_sig & ABI metadata merging
//   - i8051 / pic entry-block incoming reg arg copy ordering before entry allocas
//   - msp430 / i8051 abi_group_words >= 2 (i32 2-word arg crossing reg/stack boundary)
target "msp430-unknown-elf"

func @mix_i32_group(%a: i16, %b: i16, %c: i16, %wide: i32, %tail: i16) -> i32 cc "c" nounwind {
.entry:
    %slot = alloca.ptr 8, align 2
    store.i16 %a, %slot, align 2
    %p1 = ptr_add.i16 %slot, 2
    store.i16 %b, %p1, align 2
    %p2 = ptr_add.i16 %slot, 4
    store.i16 %c, %p2, align 2
    %p3 = ptr_add.i16 %slot, 6
    store.i16 %tail, %p3, align 2

    %l0 = load.i16 %slot, align 2
    %l1 = load.i16 %p1, align 2
    %l2 = load.i16 %p2, align 2
    %l3 = load.i16 %p3, align 2

    %s0 = add.i16 %l0, %l1 [wrap]
    %s1 = add.i16 %l2, %l3 [wrap]
    %s2 = add.i16 %s0, %s1 [wrap]
    %s32 = zext.i32 %s2
    %res = add.i32 %wide, %s32 [wrap]
    ret %res
}

export func @main() -> i16 cc "c" nounwind {
.entry:
    %w = const.i32 70000
    %r = call @mix_i32_group(1, 2, 3, %w, 4)
    %ok = cmp_eq.i32 %r, 70010
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
