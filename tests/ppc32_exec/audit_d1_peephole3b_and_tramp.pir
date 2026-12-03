// Regression test for D1_enc_ppc_mips (PPC32 asm & direct encoder):
// 1. Peephole 3b (4-insn post-inc) must preserve upper 16 bits of s.
// 2. Chained copy-trampolines (where first trampoline precedes its predecessor)
//    must not delete a still-referenced block.
// 3. Peephole 7 (lhzu + extsh -> lhau) must invalidate cr0_valid when base_r == cr0_reg.

target "powerpc-unknown-elf"

@g_h16 = global align 2 { i16 -10, i16 20, i16 -30, i16 40 }

// Exercises Peephole 3b: post-increment a 32-bit counter whose upper 16 bits are nonzero,
// while testing (old_s & 0xFFFF) != 0.
func @postinc_hi16(%init: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %s0 = alloca i32, align 4
    store.i32 %init, %s0, align 4
    jmp .loop(0, %init)

.loop(%acc: i32, %s: i32):
    %s_next = add.i32 %s, 1 [wrap]
    %s_old  = add.i32 %s_next, -1 [wrap]
    %lo16   = and.i32 %s_old, 65535
    %nz     = cmp_ne.i32 %lo16, 0
    %acc1   = add.i32 %acc, %lo16 [wrap]
    br %nz, .cont, .done

.cont:
    // Stop after at most 4 steps
    %done_c = cmp_eq.i32 %s_next, 65539
    br %done_c, .done, .loop(%acc1, %s_next)

.done:
    // Return updated s_next combined with acc so both s (with upper 16 bits!) and lo16 are checked.
    %res = xor.i32 %s_next, %acc
    ret %res
}

// Exercises chained single-predecessor copy trampolines where B1 precedes B3:
// B3 -> B1 -> B2 -> B4 (phi-copy edges).
func @tramp_chain(%sel: i32, %a: i32, %b: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %c0 = cmp_eq.i32 %sel, 0
    br %c0, .from_zero, .dispatch

.tramp1(%x1: i32, %y1: i32):
    jmp .tramp2(%y1, %x1)

.tramp2(%x2: i32, %y2: i32):
    jmp .join(%x2, %y2)

.dispatch:
    %c1 = cmp_eq.i32 %sel, 1
    br %c1, .pred_of_t1, .from_other

.pred_of_t1:
    %a1 = add.i32 %a, 10 [wrap]
    %b1 = add.i32 %b, 20 [wrap]
    jmp .tramp1(%a1, %b1)

.from_zero:
    jmp .join(%a, %b)

.from_other:
    %a2 = add.i32 %a, 3 [wrap]
    jmp .join(%a2, %b)

.join(%rx: i32, %ry: i32):
    %d = sub.i32 %rx, %ry [wrap]
    ret %d
}

// Exercises lhzu + extsh -> lhau with base pointer tested against 0.
func @sum_i16_ptr(%p: ptr, %n: i32) -> i32 cc "c" noinline nounwind {
.entry:
    jmp .loop(%p, %n, 0)

.loop(%cur: ptr, %rem: i32, %sum: i32):
    %ok = cmp_gt_s.i32 %rem, 0
    br %ok, .body, .done

.body:
    %v16  = load.i16 %cur, align 2
    %v32  = sext.i32 %v16
    %sum1 = add.i32 %sum, %v32 [wrap]
    %cur1 = ptr_add.i32 %cur, 2
    %rem1 = sub.i32 %rem, 1 [wrap]
    %null = cmp_eq.ptr %cur1, null
    br %null, .done, .loop(%cur1, %rem1, %sum1)

.done:
    ret %sum
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1a. init = 0x00010000 (65536): lo16 == 0 -> stops immediately, s_next = 65537, acc = 0 -> 65537
    %p1 = call @postinc_hi16(65536)
    %ok1 = cmp_eq.i32 %p1, 65537
    br %ok1, .t2, .f1
.f1: ret 1

.t2:
    // 1b. init = -1 (0xFFFFFFFF): lo16 = 65535 (nz), s_next = 0; next iter lo16 = 0 -> stops with s_next = 1, acc = 65535 -> 1 ^ 65535 = 65534
    %p2 = call @postinc_hi16(-1)
    %ok2 = cmp_eq.i32 %p2, 65534
    br %ok2, .t3, .f2
.f2: ret 2

.t3:
    // 1c. init = 0x00010001 (65537):
    // iter0: s=65537, lo16=1, s_next=65538, acc1=1
    // iter1: s=65538, lo16=2, s_next=65539, acc1=3 -> done_c true! returns s_next ^ acc = 65539 ^ 1 = 65538
    %p3 = call @postinc_hi16(65537)
    %ok3 = cmp_eq.i32 %p3, 65538
    br %ok3, .t4, .f3
.f3: ret 3

.t4:
    // 2. Chained copy-trampolines
    %t1 = call @tramp_chain(1, 5, 100)
    // pred_of_t1: a1=15, b1=120 -> tramp1(15, 120) -> tramp2(120, 15) -> join(120, 15) -> 105
    %ok4 = cmp_eq.i32 %t1, 105
    br %ok4, .t5, .f4
.f4: ret 4

.t5:
    // 3. sum_i16_ptr: -10 + 20 - 30 + 40 = 20
    %arr = addr @g_h16
    %s16 = call @sum_i16_ptr(%arr, 4)
    %ok5 = cmp_eq.i32 %s16, 20
    br %ok5, .done, .f5
.f5: ret 5

.done:
    ret 0
}
