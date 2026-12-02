// Regression test for BE32-02: demanded-bits propagation across reverse-ordered >16 block chain.

func @get_one() -> i32 cc "c" noinline nounwind {
.entry:
    ret 1
}

func @get_byte() -> i32 cc "c" noinline nounwind {
.entry:
    ret 255
}

func @chain_rev(%c: i32, %raw: i32) -> i32 cc "c" noinline nounwind {
.b0:
    %t = trunc.i8 %raw
    %x = sext.i32 %t
    %k0 = cmp_ne.i32 %c, 0
    br %k0, .b1(%x), .dead
.b19(%p19: i32):
    %hi = shr.i32 %p19, 8
    %is_bad = cmp_eq.i32 %hi, 0
    %res = zext.i32 %is_bad
    ret %res
.b18(%p18: i32):
    %k18 = cmp_ne.i32 %c, 0
    br %k18, .b19(%p18), .dead
.b17(%p17: i32):
    %k17 = cmp_ne.i32 %c, 0
    br %k17, .b18(%p17), .dead
.b16(%p16: i32):
    %k16 = cmp_ne.i32 %c, 0
    br %k16, .b17(%p16), .dead
.b15(%p15: i32):
    %k15 = cmp_ne.i32 %c, 0
    br %k15, .b16(%p15), .dead
.b14(%p14: i32):
    %k14 = cmp_ne.i32 %c, 0
    br %k14, .b15(%p14), .dead
.b13(%p13: i32):
    %k13 = cmp_ne.i32 %c, 0
    br %k13, .b14(%p13), .dead
.b12(%p12: i32):
    %k12 = cmp_ne.i32 %c, 0
    br %k12, .b13(%p12), .dead
.b11(%p11: i32):
    %k11 = cmp_ne.i32 %c, 0
    br %k11, .b12(%p11), .dead
.b10(%p10: i32):
    %k10 = cmp_ne.i32 %c, 0
    br %k10, .b11(%p10), .dead
.b9(%p9: i32):
    %k9 = cmp_ne.i32 %c, 0
    br %k9, .b10(%p9), .dead
.b8(%p8: i32):
    %k8 = cmp_ne.i32 %c, 0
    br %k8, .b9(%p8), .dead
.b7(%p7: i32):
    %k7 = cmp_ne.i32 %c, 0
    br %k7, .b8(%p7), .dead
.b6(%p6: i32):
    %k6 = cmp_ne.i32 %c, 0
    br %k6, .b7(%p6), .dead
.b5(%p5: i32):
    %k5 = cmp_ne.i32 %c, 0
    br %k5, .b6(%p5), .dead
.b4(%p4: i32):
    %k4 = cmp_ne.i32 %c, 0
    br %k4, .b5(%p4), .dead
.b3(%p3: i32):
    %k3 = cmp_ne.i32 %c, 0
    br %k3, .b4(%p3), .dead
.b2(%p2: i32):
    %k2 = cmp_ne.i32 %c, 0
    br %k2, .b3(%p2), .dead
.b1(%p1: i32):
    %k1 = cmp_ne.i32 %c, 0
    br %k1, .b2(%p1), .dead
.dead:
    ret 99
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %c = call @get_one()
    %b = call @get_byte()
    %r = call @chain_rev(%c, %b)
    ret %r
}
