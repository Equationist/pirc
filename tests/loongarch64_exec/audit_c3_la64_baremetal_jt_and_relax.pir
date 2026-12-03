// Regression tests for Audit Track C3 (LoongArch64 asm + direct ELF encoder):
//   1. Taking address of weak/extern symbol on bare-metal (loongarch64-unknown-elf)
//      must use PC-relative la.local / PCALA_HI20+LO12 (never GOT loads).
//   2. Exported function with jump-table switch must emit cross-section PCREL32
//      relocations against a local .Lfn_base anchor (safe for -shared linking).
//   3. Large bitwise immediates (ANDI/ORI/XORI outside 0..4095) and branch
//      relaxation heuristics work cleanly end-to-end.

weak @weak_data = global i64 = 0x1122334455667788, align 8
@local_arr = global [1024 x i64] = zeroinit, align 8

export func @la64_switch(%x: i32) -> i64 noinline nounwind {
.entry:
    switch.i32 %x, default .def [
        0 -> .c0,
        1 -> .c1,
        2 -> .c2,
        3 -> .c3,
        4 -> .c4,
        5 -> .c5,
        6 -> .c6,
        7 -> .c7
    ]
.c0:
    ret 100
.c1:
    ret 200
.c2:
    ret 300
.c3:
    ret 400
.c4:
    ret 500
.c5:
    ret 600
.c6:
    ret 700
.c7:
    ret 800
.def:
    ret -1
}

func @la64_baremetal_addr_and_bitops(%x: i64) -> i64 noinline nounwind {
.entry:
    %wp = addr @weak_data
    %wv = load.i64 %wp, align 8
    %lp = addr @local_arr
    %lp_far = ptr_add.i64 %lp, 4120
    store.i64 %wv, %lp_far, align 8
    %rv = load.i64 %lp_far, align 8
    %a0 = and.i64 %rv, -17
    %a1 = or.i64 %a0, -256
    %a2 = xor.i64 %a1, %x
    ret %a2
}

export func @main() -> i32 {
.entry:
    %s0 = call @la64_switch(0: i32)
    %s3 = call @la64_switch(3: i32)
    %s7 = call @la64_switch(7: i32)
    %sd = call @la64_switch(42: i32)
    %ok0 = cmp_eq.i64 %s0, 100
    br %ok0, .chk3, .fail1
.chk3:
    %ok3 = cmp_eq.i64 %s3, 400
    br %ok3, .chk7, .fail1
.chk7:
    %ok7 = cmp_eq.i64 %s7, 800
    br %ok7, .chkd, .fail1
.chkd:
    %okd = cmp_eq.i64 %sd, -1
    br %okd, .chk_addr, .fail1

.chk_addr:
    %v = call @la64_baremetal_addr_and_bitops(0x55: i64)
    // (0x1122334455667788 & -17) | -256 = 0xFFFFFFFFFFFFFF88; ^ 0x55 = 0xFFFFFFFFFFFFFFDD (-35)
    %expected = const.i64 -35
    %okv = cmp_eq.i64 %v, %expected
    br %okv, .pass, .fail2

.pass:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
}
