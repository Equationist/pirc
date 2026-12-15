; MODE: HIR
; Regression for B3 Bug #5: redundant default-targeting cases (point or range)
; must be pruned so pir_opt_edge_split cannot invalidate pir_target_plan_switch
; jump-table selection.
; EXPECT_LIR_CONTAINS: switch.i32
; EXPECT_LIR_FORBIDS: 1000000
.target "aarch64-apple-darwin"

.proc export @sw_range_def (%flag: i8, %x: i32) : i32, cc "c", nounwind
entry:
    br %flag, sw, def(99)
sw:
    switch.i32 %x, def(99)
        .range_u 1, 2, b1
        .case 3, b2
        .case 4, b3
        .case 5, b4
        .range_u 1000000, 2000000, def(99)
    .endswitch
b1:
    ret 11
b2:
    ret 22
b3:
    ret 33
b4:
    ret 44
def (%v: i32):
    ret %v
.endproc
