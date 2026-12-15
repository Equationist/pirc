; MODE: HIR
; EXPECT_RET: 0
; Regression for B4:
;   1. Exact single-rounding of f16 decimal literals (no f32 double-rounding).
;   2. i16 <-> f16 untyped literal inference in bitcast.
.target "aarch64-apple-darwin"

.data @g_f16_mid, f16, align 2
    .f16 f16:0x3c01
.enddata

.proc export @main () : i32, cc "c", nounwind
entry:
    %h_const = const.f16 f16:0x3c01
    %b_const = bitcast.i16 %h_const
    %ok1 = cmp_eq.i16 %b_const, 15361
    %pg = addr @g_f16_mid
    %h_glob = load.f16 %pg, align 2
    %b_glob = bitcast.i16 %h_glob
    %ok2 = cmp_eq.i16 %b_glob, 15361
    %bc_i16 = bitcast.i16 f16:0x3e00
    %ok3 = cmp_eq.i16 %bc_i16, 15872
    %bc_f16 = bitcast.f16 15872
    %bc_back = bitcast.i16 %bc_f16
    %ok4 = cmp_eq.i16 %bc_back, 15872
    %bc_mid = bitcast.i16 f16:0x3c01
    %ok5 = cmp_eq.i16 %bc_mid, 15361
    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %a1, %ok3
    %a3 = and.i8 %a2, %ok4
    %a4 = and.i8 %a3, %ok5
    %z = zext.i32 %a4
    %ret = sub.i32 1, %z
    ret %ret
.endproc
