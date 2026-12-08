// OPT_LEVEL: -O3
// EXPECT_LIR_CONTAINS: [trap_u]
// EXPECT_LIR_CONTAINS: zext.v8i16
// EXPECT_RET: 0
// Regression test:
// 1) O3 byte-SAD vectorization must NOT drop [trap_s]/[trap_u]/[trap] flags on diff/neg.
// 2) O3 byte-SAD vectorization on non-zero address space (ptr<1>) must preserve
//    the base pointer's address space and pass LIR verification.

target "aarch64-apple-darwin"

@rom_a = data addrspace(1) align 1 { "\x10\x20\x30\x40\x50\x60\x70\x80\x90\xa0\xb0\xc0\xd0\xe0\xf0\x00" }
@rom_b = data addrspace(1) align 1 { "\x00\x10\x20\x30\x40\x50\x60\x70\x80\x90\xa0\xb0\xc0\xd0\xe0\x00" }

@ram_a = data align 1 { "\x05\x06\x07\x08\x09\x0a\x0b\x0c" }
@ram_b = data align 1 { "\x01\x02\x03\x04\x05\x06\x07\x08" }

// Must NOT drop [trap_s] on diff_ins!
func @sad_trapping(%a: ptr, %b: ptr) -> i32 cc "c" noinline {
.entry:
    jmp .loop(0, 0)
.loop(%i: i32, %acc: i32):
    %c = cmp_lt_s.i32 %i, 8
    br %c, .body, .exit
.body:
    %i64 = sext.i64 %i
    %pa  = ptr_add.i64 %a, %i64
    %pb  = ptr_add.i64 %b, %i64
    %va8 = load.i8 %pa, align 1
    %vb8 = load.i8 %pb, align 1
    %va  = zext.i32 %va8
    %vb  = zext.i32 %vb8
    %d   = sub.i32 %va, %vb [trap_u]
    %neg = sub.i32 0, %d [wrap]
    %lt  = cmp_lt_s.i32 %d, 0
    %ad  = select.i32 %lt, %neg, %d
    %na  = add.i32 %acc, %ad [wrap]
    %ni  = add.i32 %i, 1 [wrap]
    jmp .loop(%ni, %na)
.exit:
    ret %acc
}

// Vectorizes cleanly with ptr<1> preserved!
func @sad_addrspace1(%a: ptr<1>, %b: ptr<1>) -> i32 cc "c" noinline {
.entry:
    jmp .loop(0, 0)
.loop(%i: i32, %acc: i32):
    %c = cmp_lt_s.i32 %i, 16
    br %c, .body, .exit
.body:
    %i64 = sext.i64 %i
    %pa  = ptr_add.i64 %a, %i64
    %pb  = ptr_add.i64 %b, %i64
    %va8 = load.i8 %pa, align 1
    %vb8 = load.i8 %pb, align 1
    %va  = zext.i32 %va8
    %vb  = zext.i32 %vb8
    %d   = sub.i32 %va, %vb [wrap]
    %neg = sub.i32 0, %d [wrap]
    %lt  = cmp_lt_s.i32 %d, 0
    %ad  = select.i32 %lt, %neg, %d
    %na  = add.i32 %acc, %ad [wrap]
    %ni  = add.i32 %i, 1 [wrap]
    jmp .loop(%ni, %na)
.exit:
    ret %acc
}

export func @main() -> i32 cc "c" {
.entry:
    %pa1 = addr @rom_a
    %pb1 = addr @rom_b
    // 15 bytes differ by 16, last byte differs by 0 -> 240
    %r1 = call @sad_addrspace1(%pa1, %pb1)
    %ok1 = cmp_eq.i32 %r1, 240
    br %ok1, .c2, .fail
.c2:
    %pa0 = addr @ram_a
    %pb0 = addr @ram_b
    // 8 bytes each differ by 4 -> 32
    %r2 = call @sad_trapping(%pa0, %pb0)
    %ok2 = cmp_eq.i32 %r2, 32
    br %ok2, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
