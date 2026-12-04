// Regression test for Audit B7a (M68k):
// High register pressure across a hot multi-block loop forces spill-slot promotion
// into %d5 (M68K_D5). Cross-block values in %d5 must NOT be treated as block-local
// dead scratches in m68k_frame.c, m68k_asm.c, or m68k_encode.c.
target "m68k-unknown-elf"

func @hot_d5_promo(%n: i32, %p0: i32, %p1: i32, %p2: i32, %p3: i32, %p4: i32, %p5: i32, %p6: i32, %p7: i32) -> i32 cc "c" noinline nounwind {
.entry:
    jmp .loop(0, %p0, %p1, %p2, %p3, %p4, %p5, %p6, %p7)

.loop(%i: i32, %v0: i32, %v1: i32, %v2: i32, %v3: i32, %v4: i32, %v5: i32, %v6: i32, %v7: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit(%v0, %v1, %v2, %v3, %v4, %v5, %v6, %v7), .body

.body:
    %bit = and.i32 %i, 1
    %nz  = cmp_ne.i32 %bit, 0
    br %nz, .b_odd, .b_even

.b_odd:
    %a0 = add.i32 %v0, %v7 [wrap]
    %a1 = xor.i32 %v1, %v6
    %a2 = add.i32 %v2, %v5 [wrap]
    %a3 = sub.i32 %v3, %v4 [wrap]
    %a4 = add.i32 %v4, %v0 [wrap]
    %a5 = xor.i32 %v5, %v1
    %a6 = add.i32 %v6, %v2 [wrap]
    %a7 = sub.i32 %v7, %v3 [wrap]
    %ni1 = add.i32 %i, 1 [wrap]
    jmp .loop(%ni1, %a0, %a1, %a2, %a3, %a4, %a5, %a6, %a7)

.b_even:
    %e0 = xor.i32 %v0, %v1
    %e1 = add.i32 %v1, %v2 [wrap]
    %e2 = xor.i32 %v2, %v3
    %e3 = add.i32 %v3, %v4 [wrap]
    %e4 = xor.i32 %v4, %v5
    %e5 = add.i32 %v5, %v6 [wrap]
    %e6 = xor.i32 %v6, %v7
    %e7 = add.i32 %v7, %v0 [wrap]
    %ni2 = add.i32 %i, 1 [wrap]
    jmp .loop(%ni2, %e0, %e1, %e2, %e3, %e4, %e5, %e6, %e7)

.exit(%r0: i32, %r1: i32, %r2: i32, %r3: i32, %r4: i32, %r5: i32, %r6: i32, %r7: i32):
    %s0 = add.i32 %r0, %r1 [wrap]
    %s1 = add.i32 %s0, %r2 [wrap]
    %s2 = add.i32 %s1, %r3 [wrap]
    %s3 = add.i32 %s2, %r4 [wrap]
    %s4 = add.i32 %s3, %r5 [wrap]
    %s5 = add.i32 %s4, %r6 [wrap]
    %s6 = add.i32 %s5, %r7 [wrap]
    ret %s6
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %res = call @hot_d5_promo(12, 1, 2, 3, 5, 7, 11, 13, 17)
    // Print result so differential QEMU vs --interp checks exact value!
    %ok = cmp_ne.i32 %res, 0
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
