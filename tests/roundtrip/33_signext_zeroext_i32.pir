.target "s390x-unknown-linux-gnu"

.proc export @id_s32 (%a: i32 signext, %b: i32 zeroext) : i32, cc "c", nounwind, signext
entry:
    %s = add.i32 %a, %b
    ret %s
.endproc

.proc export @id_u32 (%a: i32 zeroext) : i32, cc "c", nounwind, zeroext
entry:
    ret %a
.endproc
