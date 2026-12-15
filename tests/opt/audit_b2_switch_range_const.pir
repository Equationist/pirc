; OPT_LEVEL: -O2
; EXPECT_RET: 0
; Regression (B2): constant scrutinee switches with range cases (positive and
; signed-crossing-zero ranges) must fold to the matching range target, never
; erroneously falling through to default.

.target "aarch64-apple-darwin"

.proc @sw_pos_hit () : i32, nounwind, noinline
entry:
    %k = const.i32 5
    switch.i32 %k, miss
        .range_u 1, 10, hit
    .endswitch
hit:
    ret 42
miss:
    ret 99
.endproc

.proc @sw_pos_miss () : i32, nounwind, noinline
entry:
    %k = const.i32 11
    switch.i32 %k, miss
        .range_u 1, 10, hit
    .endswitch
hit:
    ret 42
miss:
    ret 99
.endproc

.proc @sw_signed_wrap_hit () : i32, nounwind, noinline
entry:
    %k = const.i32 -2
    switch.i32 %k, miss
        .range_s -5, 5, hit
    .endswitch
hit:
    ret 77
miss:
    ret 88
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = call @sw_pos_hit()
    %b = call @sw_pos_miss()
    %c = call @sw_signed_wrap_hit()
    %ok1 = cmp_eq.i32 %a, 42
    %ok2 = cmp_eq.i32 %b, 99
    %ok3 = cmp_eq.i32 %c, 77
    %t1 = and.i8 %ok1, %ok2
    %all = and.i8 %t1, %ok3
    %ret = select.i32 %all, 0, 1
    ret %ret
.endproc
