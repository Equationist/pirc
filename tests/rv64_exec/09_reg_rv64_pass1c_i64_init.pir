.target "riscv64-unknown-elf"

.proc @loop_i64_init () : i32, nounwind, noinline
entry:
    jmp loop(4294967296, 0)
loop (%iv: i64, %cnt: i32):
    %c1 = add.i32 %cnt, 1
    %v_add = add.i64 %iv, 1
    %v_trunc = trunc.i8 %v_add
    %v_next = zext.i64 %v_trunc
    %cmp = cmp_lt_u.i64 %v_next, 5
    br %cmp, loop(%v_next, %c1), done(%c1)
done (%res: i32):
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @loop_i64_init()
    %ok = cmp_eq.i32 %r, 5
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
