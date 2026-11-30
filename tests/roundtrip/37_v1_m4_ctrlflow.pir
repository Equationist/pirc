target "aarch64-apple-darwin"

sig @TcSig = (i64, i64) -> (i64, i64)

func @tc_target(%a: i64, %b: i64) -> (i64, i64) {
.entry:
    %s = add.i64 %a, %b
    %d = sub.i64 %a, %b
    ret %s, %d
}

export func @demo(%x: i32, %n: i64, %fp: ptr) -> (i64, i64) {
.entry:
    %neg = cmp_lt_s.i32 %x, -100
    trap_if %neg
    %ok = cmp_ge_s.i32 %x, -100
    assume %ok
    %buf = alloca_dyn %n, align 64
    %u = const.i64 undef
    %z = select.i64 1, %n, undef
    switch.i32 %x, default .def(undef) [
        -20..-10 -> .neg_rng(1),
        -5..5 -> .zero_rng(2),
        10 -> .pt(3),
        100..200 -> .pos_rng(4)
    ]
.neg_rng(%k: i64):
    tailcall @tc_target(%k, %z)
.zero_rng(%k: i64):
    tailcall @tc_target : @TcSig(%k, %z)
.pt(%k: i64):
    tailcall_indirect @TcSig, %fp(%k, %z)
.pos_rng(%k: i64):
    %p2 = ptrtoint.i64 %buf
    %r0 = add.i64 %k, %p2
    ret %r0, %u
.def(%k: i64):
    ret %k, %z
}
