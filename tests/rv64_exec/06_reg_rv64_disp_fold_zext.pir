.target "riscv64-unknown-elf"

.proc @test_disp_zext_neg1 (%buf: ptr, %idx_s16: i16) : i32, nounwind, noinline
entry:
    %idx = sext.i32 %idx_s16
    %z0 = zext.i64 %idx
    %p0 = ptr_add.i64 %buf, %z0
    %pi0 = ptrtoint.i64 %p0
    %low = and.i64 %pi0, 1
    %idx1 = add.i32 %idx, 1
    %z1 = zext.i64 %idx1
    %p1 = ptr_add.i64 %buf, %z1
    %v1 = load.i8 %p1, align 1
    %r1 = zext.i32 %v1
    %low32 = trunc.i32 %low
    %out = add.i32 %r1, %low32
    ret %out
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %buf = alloca i64
    store.i64 42, %buf, align 8
    %r = call @test_disp_zext_neg1(%buf, -1)
    %m = and.i32 %r, 127
    %ok = cmp_eq.i32 %m, 43
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
