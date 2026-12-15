; Regression: empty JMP block cycle must pin a canonical representative instead of eliding all labels.
.target "pic16-unknown-elf"

.proc @test_cycle (%c: i16) : i16, nounwind, noinline
entry:
    %k = cmp_ne.i16 %c, 0
    br %k, loop1, done
loop1:
    jmp loop2
loop2:
    jmp loop3
loop3:
    jmp loop1
done:
    ret 42
.endproc

.proc @main () : i32, nounwind
entry:
    %r = call @test_cycle(0)
    %r32 = zext.i32 %r
    ret %r32
.endproc
