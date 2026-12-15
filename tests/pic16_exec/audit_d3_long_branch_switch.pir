; Regression D3: PIC16 long-function (>220 words) MOVLP+GOTO paging, safe BTFSC/BTFSS
; conditional long-branch skip, paged CALL, and 2-word LSLF+BRW+MOVLP+GOTO switch table.
.target "pic16-unknown-elf"

.proc @helper (%x: i16) : i16, nounwind, noinline
entry:
    %r = add.i16 %x, 3
    ret %r
.endproc

.proc @big_paged_fn (%x: i16, %mode: i8) : i16, nounwind, noinline
entry:
    %a0 = call @helper(%x)
    %a1 = xor.i16 %a0, 17
    %a2 = add.i16 %a1, %x
    %a3 = sub.i16 %a2, 5
    %a4 = shl.i16 %a3, 1
    %a5 = shr.i16 %a4, 1
    %a6 = xor.i16 %a5, 33
    %a7 = add.i16 %a6, 7
    %a8 = sub.i16 %a7, 2
    %a9 = xor.i16 %a8, 11
    %b0 = cmp_lt_s.i16 %x, 0
    br %b0, neg, nonneg
neg:
    %n1 = sub.i16 0, %x
    %n2 = call @helper(%n1)
    %n3 = add.i16 %n2, %a9
    ret %n3
nonneg:
    %c1 = cmp_eq.i16 %x, 0
    br %c1, is_zero, do_sw
is_zero:
    %z1 = add.i16 %a9, 100
    ret %z1
do_sw:
    switch.i8 %mode, sw_def
        .case 0, sw0
        .case 1, sw1
        .case 2, sw2
        .case 3, sw3
        .case 4, sw4
        .case 5, sw5
        .case 6, sw6
        .case 7, sw7
    .endswitch
sw0:
    %s0 = add.i16 %a9, 11
    %s0b = xor.i16 %s0, 3
    %s0c = add.i16 %s0b, 1
    jmp join(%s0c)
sw1:
    %s1 = add.i16 %a9, 22
    %s1b = xor.i16 %s1, 5
    %s1c = add.i16 %s1b, 2
    jmp join(%s1c)
sw2:
    %s2 = add.i16 %a9, 33
    %s2b = xor.i16 %s2, 7
    %s2c = add.i16 %s2b, 3
    jmp join(%s2c)
sw3:
    %s3 = add.i16 %a9, 44
    %s3b = xor.i16 %s3, 9
    %s3c = add.i16 %s3b, 4
    jmp join(%s3c)
sw4:
    %s4 = add.i16 %a9, 55
    %s4b = xor.i16 %s4, 11
    %s4c = add.i16 %s4b, 5
    jmp join(%s4c)
sw5:
    %s5 = add.i16 %a9, 66
    %s5b = xor.i16 %s5, 13
    %s5c = add.i16 %s5b, 6
    jmp join(%s5c)
sw6:
    %s6 = add.i16 %a9, 77
    %s6b = xor.i16 %s6, 15
    %s6c = add.i16 %s6b, 7
    jmp join(%s6c)
sw7:
    %s7 = add.i16 %a9, 88
    %s7b = xor.i16 %s7, 17
    %s7c = add.i16 %s7b, 8
    jmp join(%s7c)
sw_def:
    %sd = add.i16 %a9, 99
    jmp join(%sd)
join (%v: i16):
    %k1 = cmp_gt_u.i16 %v, 50
    br %k1, hi, lo
hi:
    %h1 = call @helper(%v)
    %h2 = sub.i16 %h1, 20
    ret %h2
lo:
    %l1 = add.i16 %v, 10
    ret %l1
.endproc

.proc @main () : i32, nounwind
entry:
    %r0 = call @big_paged_fn(-4, 0)
    %r1 = call @big_paged_fn(0, 1)
    %r2 = call @big_paged_fn(5, 0)
    %r3 = call @big_paged_fn(5, 3)
    %r4 = call @big_paged_fn(5, 7)
    %r5 = call @big_paged_fn(5, 9)
    %t0 = add.i16 %r0, %r1
    %t1 = add.i16 %t0, %r2
    %t2 = add.i16 %t1, %r3
    %t3 = add.i16 %t2, %r4
    %t4 = add.i16 %t3, %r5
    %lo = and.i16 %t4, 255
    %res = zext.i32 %lo
    ret %res
.endproc
