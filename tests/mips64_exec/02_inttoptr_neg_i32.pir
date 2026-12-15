.target "mips64-unknown-elf"

.proc @id32 (%x: i32) : i32, cc "c", nounwind
entry:
    ret %x
.endproc

.proc @id64 (%x: i64) : i64, cc "c", nounwind
entry:
    ret %x
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %m1 = call @id32(-1)
    %p1 = inttoptr.ptr %m1
    %u1 = ptrtoint.i64 %p1
    %ok1 = cmp_eq.i64 %u1, 4294967295
    br %ok1, c2, f1
f1:
    ret 1
c2:
    %k1 = const.i32 -1
    %p2 = inttoptr.ptr %k1
    %u2 = ptrtoint.i64 %p2
    %ok2 = cmp_eq.i64 %u2, 4294967295
    br %ok2, c3, f2
f2:
    ret 2
c3:
    %big = call @id64(8589934591)
    %pb = inttoptr.ptr %big
    %lo = ptrtoint.i32 %pb
    %ok3 = cmp_eq.i32 %lo, -1
    br %ok3, c4, f3
f3:
    ret 3
c4:
    %big2 = call @id64(4294967297)
    %pb2 = inttoptr.ptr %big2
    %lo2 = ptrtoint.i32 %pb2
    %ok4 = cmp_eq.i32 %lo2, 1
    br %ok4, pass, f4
f4:
    ret 4
pass:
    ret 0
.endproc
