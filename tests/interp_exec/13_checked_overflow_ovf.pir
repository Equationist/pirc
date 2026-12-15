; MODE: LIR
; EXPECT_RET: 37
.target "x86_64-unknown-linux-gnu"

.proc export @main () : i32, cc "c", nounwind
entry:
    %s1, %o1 = add_ovf_s.i32 2147483647, 1
    %s2, %o2 = add_ovf_u.i32 2147483647, 1
    %s3, %o3 = add_ovf_u.i32 -1, 1
    %s4, %o4 = sub_ovf_s.i32 -2147483648, 1
    %s5, %o5 = sub_ovf_u.i32 0, 1
    %s6, %o6 = mul_ovf_s.i32 100000, 100000
    %s7, %o7 = mul_ovf_u.i32 1000, 37
    %k1 = cmp_eq.i32 %s1, -2147483648
    %k2 = cmp_eq.i8 %o1, 1
    %k3 = cmp_eq.i8 %o2, 0
    %k4 = cmp_eq.i32 %s3, 0
    %k5 = cmp_eq.i8 %o3, 1
    %k6 = cmp_eq.i32 %s4, 2147483647
    %k7 = cmp_eq.i8 %o4, 1
    %k8 = cmp_eq.i8 %o5, 1
    %k9 = cmp_eq.i8 %o6, 1
    %k10 = cmp_eq.i8 %o7, 0
    %k11 = cmp_eq.i32 %s7, 37000
    %a1 = and.i8 %k1, %k2
    %a2 = and.i8 %k3, %k4
    %a3 = and.i8 %k5, %k6
    %a4 = and.i8 %k7, %k8
    %a5 = and.i8 %k9, %k10
    %b1 = and.i8 %a1, %a2
    %b2 = and.i8 %a3, %a4
    %b3 = and.i8 %a5, %k11
    %c1 = and.i8 %b1, %b2
    %ok = and.i8 %c1, %b3
    br %ok, done(%s7), fail
done (%v: i32):
    %res = div_u.i32 %v, 1000
    ret %res
fail:
    trap
.endproc
