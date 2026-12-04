// Regression test for B6 SPARC32 fixes:
// 1. Dynamic alloca with align 16 must pad stack allocation by extra alignment bytes
//    (al > 8u on SPARC32's 8-byte stack alignment) so writing the full buffer never
//    clobbers neighboring local stack slots or caller frame.
// 2. Subword load + sext in a loop and switch case block-arg use must not misclassify
//    val_u16_bounded or load_signed_ext.
target "sparc-unknown-elf"

func @clobber_check(%p: ptr, %n: i32) -> i32 cc "c" noinline nounwind {
.entry:
    jmp .loop(0, 0)
.loop(%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit, .body
.body:
    %ep = ptr_add.i32 %p, %i
    %b  = load.i8 %ep, align 1
    %bi = zext.i32 %b
    %na = add.i32 %acc, %bi [wrap]
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop(%ni, %na)
.exit:
    ret %acc
}

func @test_alloca_dyn_align16(%sz: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %s1 = alloca.ptr 8, align 8
    %s2 = alloca.ptr 8, align 8
    store.i32 305419896, %s1, align 4   // 0x12345678
    store.i32 -1412567295, %s2, align 4 // 0xABCDEF01

    // Request align 16 dynamic alloca; also allocate an odd-8B alloca first to
    // force %sp to be 8-mod-16 on entry to the align-16 alloca!
    %pad = alloca_dyn 8, align 8
    store.i32 111, %pad, align 4

    %buf = alloca_dyn %sz, align 16
    %pi  = ptrtoint.i32 %buf
    %mis = and.i32 %pi, 15
    %aligned = cmp_eq.i32 %mis, 0
    br %aligned, .fill, .fail_align

.fill:
    jmp .floop(0)
.floop(%i: i32):
    %done = cmp_ge_s.i32 %i, %sz
    br %done, .verify, .fbody
.fbody:
    %ep = ptr_add.i32 %buf, %i
    %bv = trunc.i8 %i
    store.i8 %bv, %ep, align 1
    %ni = add.i32 %i, 1 [wrap]
    jmp .floop(%ni)

.verify:
    %sum = call @clobber_check(%buf, %sz)
    %v1  = load.i32 %s1, align 4
    %v2  = load.i32 %s2, align 4
    %vp  = load.i32 %pad, align 4
    %ok1 = cmp_eq.i32 %v1, 305419896
    br %ok1, .v2chk, .fail_s1
.v2chk:
    %ok2 = cmp_eq.i32 %v2, -1412567295
    br %ok2, .vpchk, .fail_s2
.vpchk:
    %okp = cmp_eq.i32 %vp, 111
    br %okp, .okret, .fail_pad
.okret:
    ret %sum
.fail_align:
    ret -1
.fail_s1:
    ret -2
.fail_s2:
    ret -3
.fail_pad:
    ret -4
}

func @test_signed_load_switch(%p: ptr, %sel: i32) -> i32 cc "c" noinline nounwind {
.entry:
    %b = load.i8 %p, align 1
    %s = sext.i32 %b
    switch.i32 %sel, default .def(%s) [
        0 -> .c0(%b),
        1 -> .c1(%b)
    ]
.c0(%v0: i8):
    %z0 = zext.i32 %v0
    ret %z0
.c1(%v1: i8):
    %s1 = sext.i32 %v1
    ret %s1
.def(%vd: i32):
    ret %vd
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // Sum of 0..31 = 496
    %r0 = call @test_alloca_dyn_align16(32)
    %ok0 = cmp_eq.i32 %r0, 496
    br %ok0, .c1, .fail1

.c1:
    // Sum of 0..15 = 120
    %r1 = call @test_alloca_dyn_align16(16)
    %ok1 = cmp_eq.i32 %r1, 120
    br %ok1, .c2, .fail2

.c2:
    %slot = alloca.ptr 4, align 4
    store.i8 -7, %slot, align 1
    // case 0 expects zext(0xF9) == 249 (must NOT have been promoted to ldsb!)
    %sw0 = call @test_signed_load_switch(%slot, 0)
    %ok2 = cmp_eq.i32 %sw0, 249
    br %ok2, .c3, .fail3

.c3:
    %sw1 = call @test_signed_load_switch(%slot, 1)
    %ok3 = cmp_eq.i32 %sw1, -7
    br %ok3, .pass, .fail4

.pass:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
.fail3:
    ret 3
.fail4:
    ret 4
}
