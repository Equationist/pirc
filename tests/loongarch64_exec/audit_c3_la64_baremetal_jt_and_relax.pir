; Regression tests for Audit Track C3 (LoongArch64 asm + direct ELF encoder):
;   1. Taking address of weak/extern symbol on bare-metal (loongarch64-unknown-elf)
;      must use PC-relative la.local / PCALA_HI20+LO12 (never GOT loads).
;   2. Exported function with jump-table switch must emit cross-section PCREL32
;      relocations against a local .Lfn_base anchor (safe for -shared linking).
;   3. Large bitwise immediates (ANDI/ORI/XORI outside 0..4095) and branch
;      relaxation heuristics work cleanly end-to-end.

.data weak @weak_data, i64, align 8
    .i64 1234605616436508552
.enddata
.data @local_arr, array(1024, i64), align 8
    .zero
.enddata

.proc export @la64_switch (%x: i32) : i64, nounwind, noinline
entry:
    switch.i32 %x, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
        .case 5, c5
        .case 6, c6
        .case 7, c7
    .endswitch
c0:
    ret 100
c1:
    ret 200
c2:
    ret 300
c3:
    ret 400
c4:
    ret 500
c5:
    ret 600
c6:
    ret 700
c7:
    ret 800
def:
    ret -1
.endproc

.proc @la64_baremetal_addr_and_bitops (%x: i64) : i64, nounwind, noinline
entry:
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
.endproc

.proc export @main () : i32
entry:
    %s0 = call @la64_switch(0: i32)
    %s3 = call @la64_switch(3: i32)
    %s7 = call @la64_switch(7: i32)
    %sd = call @la64_switch(42: i32)
    %ok0 = cmp_eq.i64 %s0, 100
    br %ok0, chk3, fail1
chk3:
    %ok3 = cmp_eq.i64 %s3, 400
    br %ok3, chk7, fail1
chk7:
    %ok7 = cmp_eq.i64 %s7, 800
    br %ok7, chkd, fail1
chkd:
    %okd = cmp_eq.i64 %sd, -1
    br %okd, chk_addr, fail1
chk_addr:
    %v = call @la64_baremetal_addr_and_bitops(85: i64)
    %expected = const.i64 -35
    %okv = cmp_eq.i64 %v, %expected
    br %okv, pass, fail2
pass:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
.endproc
