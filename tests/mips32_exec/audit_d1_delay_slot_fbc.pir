// Regression test for D1_enc_ppc_mips (MIPS32 delay-slot scheduler):
// 1. Must never hoist an independent GP instruction across MI_T2_FBC into
//    the following MI_RV32_J delay slot (would be skipped on taken branch).
// 2. Must track implicit $f18/$f16/$1 clobbers of FCVT_* ops under FP pressure.

target "mips-unknown-elf"

@g_slot = global i32 = 0, align 4

@g_cur = global f64 = 0.0, align 8

func @fbc_store(%a: f64, %b: f64, %v: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %p = addr @g_slot
    %pf = addr @g_cur
    store.i32 %v, %p, align 4
    store.f64 %a, %pf, align 8
    jmp .loop
.loop:
    %cur = load.f64 %pf, align 8
    %next = fadd.f64 %cur, 1.0
    store.f64 %next, %pf, align 8
    %old = load.i32 %p, align 4
    %nv = add.i32 %old, 7 [wrap]
    store.i32 %nv, %p, align 4
    %c = fcmp_oeq.f64 %cur, %b
    br %c, .done, .loop
.done:
    %r1 = load.i32 %p, align 4
    %o1 = add.i32 %r1, 100 [wrap]
    ret %o1
}

func @fbc_gp_val(%a: f64, %b: f64, %x: i32) -> i32 cc "c" noinline nounwind {
.entry:
    jmp .loop(%a, %x)
.loop(%cur: f64, %val: i32):
    %y = add.i32 %val, 13 [wrap]
    %c = fcmp_oge.f64 %cur, %b
    br %c, .done, .loop(%b, %y)
.done:
    %r1 = add.i32 %y, 1 [wrap]
    ret %r1
}

func @fcvt_fp_pressure(%n: i32, %seed: f64) -> i32 cc "c" noinline nounwind {
.entry:
    %f0  = fadd.f64 %seed, 1.0
    %f1  = fadd.f64 %f0, 2.0
    %f2  = fadd.f64 %f1, 3.0
    %f3  = fadd.f64 %f2, 4.0
    %f4  = fadd.f64 %f3, 5.0
    %f5  = fadd.f64 %f4, 6.0
    %f6  = fadd.f64 %f5, 7.0
    %f7  = fadd.f64 %f6, 8.0
    %f8  = fadd.f64 %f7, 9.0
    %f9  = fadd.f64 %f8, 10.0
    %f10 = fadd.f64 %f9, 11.0
    %f11 = fadd.f64 %f10, 12.0
    %f12 = fadd.f64 %f11, 13.0
    %f13 = fadd.f64 %f12, 14.0
    %c0  = cmp_ne.i32 %n, 0
    br %c0, .cvt_branch, .other
.cvt_branch:
    %u0 = sitofp.f64 %n
    %u1 = uitofp.f64 %n
    %i0 = fptosi.i32 %f0
    %i1 = fptoui.i32 %f1
    %s0 = fadd.f64 %f0, %f1
    %s1 = fadd.f64 %s0, %f2
    %s2 = fadd.f64 %s1, %f3
    %s3 = fadd.f64 %s2, %f4
    %s4 = fadd.f64 %s3, %f5
    %s5 = fadd.f64 %s4, %f6
    %s6 = fadd.f64 %s5, %f7
    %s7 = fadd.f64 %s6, %f8
    %s8 = fadd.f64 %s7, %f9
    %s9 = fadd.f64 %s8, %f10
    %s10 = fadd.f64 %s9, %f11
    %s11 = fadd.f64 %s10, %f12
    %s12 = fadd.f64 %s11, %f13
    %s13 = fadd.f64 %s12, %u0
    %s14 = fadd.f64 %s13, %u1
    %si  = fptosi.i32 %s14
    %t1  = add.i32 %si, %i0 [wrap]
    %t2  = add.i32 %t1, %i1 [wrap]
    ret %t2
.other:
    %z = fptosi.i32 %f13
    ret %z
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // Taken MI_T2_FBC on iter 0: a==b (3.5==3.5), store 17 must NOT be skipped!
    %r1 = call @fbc_store(3.5, 3.5, 10)
    %ok1 = cmp_eq.i32 %r1, 117
    br %ok1, .t2, .f1
.f1: ret 1

.t2:
    // Taken MI_T2_FBC on iter 1: 3.5 -> 4.5 == 4.5, stores 27 then 34 -> 134
    %r2 = call @fbc_store(3.5, 4.5, 20)
    %ok2 = cmp_eq.i32 %r2, 134
    br %ok2, .t3, .f2
.f2: ret 2

.t3:
    // Loop backedge after MI_T2_FBC: a>=b on iter 0 (2.0>=2.0): y=30+13=43, ret 44!
    // (Before fix, addiu was hoisted across MI_T2_FBC into j .loop delay slot!)
    %r3 = call @fbc_gp_val(2.0, 2.0, 30)
    %ok3 = cmp_eq.i32 %r3, 44
    br %ok3, .t4, .f3
.f3: ret 3

.t4:
    // Loop backedge taken once: 1.0<2.0 -> y=43 -> loop(2.0, 43) -> y=56 -> ret 57!
    %r4 = call @fbc_gp_val(1.0, 2.0, 30)
    %ok4 = cmp_eq.i32 %r4, 57
    br %ok4, .t5, .f4
.f4: ret 4

.t5:
    // FP register pressure across FCVT_* ops
    %r5 = call @fcvt_fp_pressure(5, 0.0)
    // f0=1, f1=3, f2=6, f3=10, f4=15, f5=21, f6=28, f7=36, f8=45, f9=55, f10=66, f11=78, f12=91, f13=105
    // sum(f0..f13) = 560, u0=5, u1=5 -> s14=570, i0=1, i1=3 -> 574
    %ok5 = cmp_eq.i32 %r5, 574
    br %ok5, .done, .f5
.f5: ret 5

.done:
    ret 0
}
