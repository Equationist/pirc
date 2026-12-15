; Pre-release regression test for Thumb-1 (ARMv6-M):
;   Odd halfword (width == 2) SP-relative load/store must not emit invalid
;   `ldrh/strh rN, [rN, #1|#3]` in asm or truncate bit 0 in direct encoder.

.target "thumbv6m-none-eabi"

.type @Buf16, array, 16, i8

.proc @odd_halfword_sp (%do_odd: i32, %val: i16) : i32, cc "c", nounwind, noinline
entry:
    %buf = alloca @Buf16, align 4
    %c = cmp_ne.i32 %do_odd, 0
    br %c, odd_blk, even_blk
odd_blk:
    ; Odd SP-relative halfword offsets (+1 and +3) must fall through to add+ldrh/strh #0
    %p1 = ptr_add.i32 %buf, 1
    store.i16 %val, %p1, align 2 [volatile]
    %v1 = load.i16 %p1, align 2 [volatile]
    %p3 = ptr_add.i32 %buf, 3
    store.i16 %v1, %p3, align 2 [volatile]
    %v3 = load.i16 %p3, align 2 [volatile]
    %r_odd = zext.i32 %v3
    ret %r_odd
even_blk:
    ; Even halfword offsets (+2, +6) and odd byte offsets (+1, +3) executed live on Cortex-M0
    %p2 = ptr_add.i32 %buf, 2
    store.i16 %val, %p2, align 2
    %v2 = load.i16 %p2, align 2
    %pb1 = ptr_add.i32 %buf, 1
    store.i8 90, %pb1, align 1
    %pb3 = ptr_add.i32 %buf, 3
    %b3 = load.i8 %pb3, align 1
    %b1 = load.i8 %pb1, align 1
    %z2 = zext.i32 %v2
    %z1 = zext.i32 %b1
    %z3 = zext.i32 %b3
    %t = add.i32 %z2, %z1
    %res = add.i32 %t, %z3
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; val = 0x1234 (4660): bytes at buf[2..3] = 0x34, 0x12 (LE) -> b3 = 0x12 (18), b1 = 90
    ; expected = 4660 + 90 + 18 = 4768
    %flag_slot = alloca i32, align 4
    store.i32 0, %flag_slot, align 4 [volatile]
    %flag = load.i32 %flag_slot, align 4 [volatile]
    %r = call @odd_halfword_sp(%flag, 4660)
    %ok = cmp_eq.i32 %r, 4768
    br %ok, ok_blk, fail_blk
ok_blk:
    ret 0
fail_blk:
    ret 1
.endproc
