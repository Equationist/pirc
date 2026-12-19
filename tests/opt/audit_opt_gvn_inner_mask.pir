; OPT_LEVEL: -O2
; EXPECT_RET: 0
; Regression (B1): GVN demanded-bits inner-mask stripping mutates a single-use
; instruction in place (e.g. xor(and(x, 65535), y) -> xor(x, y)). It must
; invalidate the stale GVN table entry and range/const metadata for the mutated
; value so a subsequent expression with the old operands does not CSE into the
; mutated instruction.

.target "aarch64-apple-darwin"

.proc @check_inner_mask_xor (%x: i32, %y: i32) : i32, cc "c", noinline
entry:
    %m   = and.i32 %x, 65535
    %t1  = xor.i32 %m, %y
    %r1  = and.i32 %t1, 255
    %t2  = xor.i32 %m, %y
    %sum = add.i32 %r1, %t2
    ret %sum
.endproc

.proc @check_inner_mask_add (%x: i32, %y: i32) : i32, cc "c", noinline
entry:
    %m   = and.i32 %x, 65535
    %t1  = add.i32 %m, %y
    %r1  = and.i32 %t1, 255
    %t2  = add.i32 %m, %y
    %res = xor.i32 %r1, %t2
    ret %res
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; x = 0x12345678 (305419896), y = 0x11110000 (286326784)
    ; m = 0x00005678 (22136)
    ; t2_xor = 0x11115678, r1 = 0x78 -> sum = 0x111156F0 (286349040)
    %a = call @check_inner_mask_xor(305419896, 286326784)
    %ok1 = cmp_eq.i32 %a, 286349040
    br %ok1, check2, fail
check2:
    ; t2_add = 0x11115678, r1 = 0x78 -> xor = 0x11115600 (286348800)
    %b = call @check_inner_mask_add(305419896, 286326784)
    %ok2 = cmp_eq.i32 %b, 286348800
    br %ok2, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
