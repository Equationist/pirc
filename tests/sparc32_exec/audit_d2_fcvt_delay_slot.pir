// Regression test for D2 SPARC32 delay-slot / scheduling barriers around FCVT_F2I & FCVT_I2F:
// 1. Store immediately before trapping fptosi [trap] + call/branch must NOT be hoisted past FCVT_F2I.
// 2. High FP register pressure (forcing spills/reloads into %f26/%f28/%f30) across fptosi/uitofp
//    followed by a branch/call must NOT hoist FP ops across FCVT scratch clobbers.
target "sparc-unknown-elf"

@g_log = global i32 = 0, align 4

func @sink(%v: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %p = addr @g_log
    %cur = load.i32 %p, align 4
    %sum = add.i32 %cur, %v [wrap]
    ret %sum
}

// Store before trapping fptosi followed immediately by a call.
func @store_before_trap_fcvt(%x: f64, %tag: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %p = addr @g_log
    store.i32 %tag, %p, align 4
    %iv = fptosi.i32 %x [trap]
    %r  = call @sink(%iv)
    ret %r
}

// High FP pressure (16 live f64 values) across fptosi + uitofp + conditional branch.
func @fp_pressure_fcvt(%a: f64, %b: f64, %u: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %c1  = const.f64 1.0
    %c2  = const.f64 2.0
    %v0  = fadd.f64 %a, %c1
    %v1  = fadd.f64 %v0, %c1
    %v2  = fadd.f64 %v1, %c1
    %v3  = fadd.f64 %v2, %c1
    %v4  = fadd.f64 %v3, %c1
    %v5  = fadd.f64 %v4, %c1
    %v6  = fadd.f64 %v5, %c1
    %v7  = fadd.f64 %v6, %c1
    %v8  = fadd.f64 %v7, %c1
    %v9  = fadd.f64 %v8, %c1
    %v10 = fadd.f64 %v9, %c1
    %v11 = fadd.f64 %v10, %c1
    %v12 = fadd.f64 %v11, %c1
    %v13 = fadd.f64 %v12, %c1
    %v14 = fadd.f64 %v13, %b
    %v15 = fmul.f64 %v14, %c2

    // Unsigned i32 -> f64 (clobbers %f28/%f30 and %icc) then f64 -> i32 [trap] + branch
    %uf  = uitofp.f64 %u
    %s0  = fadd.f64 %v0, %v1
    %s1  = fadd.f64 %v2, %v3
    %s2  = fadd.f64 %v4, %v5
    %s3  = fadd.f64 %v6, %v7
    %s4  = fadd.f64 %v8, %v9
    %s5  = fadd.f64 %v10, %v11
    %s6  = fadd.f64 %v12, %v13
    %s7  = fadd.f64 %v14, %v15
    %t0  = fadd.f64 %s0, %s1
    %t1  = fadd.f64 %s2, %s3
    %t2  = fadd.f64 %s4, %s5
    %t3  = fadd.f64 %s6, %s7
    %u0  = fadd.f64 %t0, %t1
    %u1  = fadd.f64 %t2, %t3
    %tot = fadd.f64 %u0, %u1
    %iv  = fptosi.i32 %tot [trap]
    %ok  = cmp_gt_s.i32 %iv, 0
    br %ok, .pos, .neg

.pos:
    %uf_i = fptoui.i32 %uf [sat]
    %half = shr.i32 %uf_i, 24
    %out  = add.i32 %iv, %half [wrap]
    ret %out

.neg:
    ret -1
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %x  = const.f64 42.0
    %r1 = call @store_before_trap_fcvt(%x, 100)
    %ok1 = cmp_eq.i32 %r1, 142
    br %ok1, .chk2, .fail1

.chk2:
    %a = const.f64 1.0
    %b = const.f64 3.0
    // v0..v13 = 2..15 (sum = 119), v14 = 18, v15 = 36 -> tot = 173
    // u = 0x81000000 (-2130706432 as signed i32), u >> 24 = 129 -> out = 173 + 129 = 302
    %r2 = call @fp_pressure_fcvt(%a, %b, -2130706432)
    %ok2 = cmp_eq.i32 %r2, 302
    br %ok2, .pass, .fail2

.pass:  ret 0
.fail1: ret 1
.fail2: ret 2
}
