.target "aarch64-apple-darwin"

.sig @PairFn (i64, i64) : (i64, i64)
.sig @TripleFn (ptr, i64) : (ptr, i64, i8)

.proc @divmod (%a: i64, %b: i64) : (i64, i64), nounwind
entry:
    %q = div_s.i64 %a, %b
    %r = rem_s.i64 %a, %b
    ret %q, %r
.endproc

.proc @quint (%x: i64) : (i64, i64, i64, i64, i64), nounwind
entry:
    %a = add.i64 %x, 1
    %b = add.i64 %x, 2
    %c = add.i64 %x, 3
    %d = add.i64 %x, 4
    %e = add.i64 %x, 5
    ret %a, %b, %c, %d, %e
.endproc

.proc @may_throw_pair (%x: i64) : (i64, i32)
entry:
    %y = trunc.i32 %x
    ret %x, %y
.endproc

.proc export @main () : i32, cc "c"
entry:
    %q, %r = call @divmod(47, 5)
    %fp = addr @divmod
    %q2, %r2 = call_indirect @PairFn, %fp(19, 4)
    %a, %b, %c, %d, %e = call @quint(10)
    invoke @may_throw_pair(%a), then ok(ret.0, ret.1), unwind err(exn)
ok (%v0: i64, %v1: i32):
    %s0 = add.i64 %q, %r
    %s1 = add.i64 %q2, %r2
    %s2 = add.i64 %s0, %s1
    %s3 = add.i64 %s2, %v0
    %s4 = add.i64 %s3, %e
    %t = trunc.i32 %s4
    %res = add.i32 %t, %v1
    ret %res
err (%ex: ptr):
    ret 99
.endproc
