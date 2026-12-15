.target "riscv64-unknown-elf"

.proc @loop_sext_cmpu (%lim8: i8) : i32, nounwind, noinline
entry:
    %lim = sext.i32 %lim8
    jmp loop(126, 0)
loop (%iv: i32, %acc: i32):
    %a1 = add.i32 %acc, %iv
    %v_add = add.i32 %iv, 1
    %v_trunc = trunc.i8 %v_add
    %v_next = sext.i32 %v_trunc
    %c = cmp_lt_u.i32 %v_next, %lim
    br %c, loop(%v_next, %a1), done(%a1)
done (%res: i32):
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @loop_sext_cmpu(-128)
    %m = and.i32 %r, 127
    %ok = cmp_eq.i32 %m, 125
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
