.target "riscv32ec-unknown-elf"

.data @exc_payload, i32, align 4
    .i32 99
.enddata

.proc @may_throw (%flag: i32) : i32
entry:
    %z = cmp_ne.i32 %flag, 0
    br %z, do_throw, no_throw
do_throw:
    %p = addr @exc_payload
    resume %p
no_throw:
    ret 17
.endproc

.proc @middle (%flag: i32) : i32
entry:
    invoke @may_throw(%flag), then normal(ret), unwind unwind(exn, %flag)
normal (%v: i32):
    %v2 = add.i32 %v, 5
    ret %v2
unwind (%e: ptr, %f: i32):
    %re = cmp_eq.i32 %f, 2
    br %re, rethrow(%e), caught(%e)
rethrow (%e2: ptr):
    resume %e2
caught (%e3: ptr):
    %pv = load.i32 %e3, align 4
    ret %pv
.endproc

.proc export @main () : i32, cc "c"
entry:
    %saved_f = const.f64 123.0
    %saved_i = const.i32 37
    %r0 = call @middle(0)
    %c0 = cmp_eq.i32 %r0, 22
    br %c0, t1, f1
f1:
    ret 1
t1:
    %r1 = call @middle(1)
    %c1 = cmp_eq.i32 %r1, 99
    br %c1, t2, f2
f2:
    ret 2
t2:
    invoke @middle(2), then ok_c(ret), unwind catch_c(exn, %saved_f, %saved_i)
ok_c (%unused: i32):
    ret 3
catch_c (%ep: ptr, %sfv: f64, %siv: i32):
    %ev = load.i32 %ep, align 4
    %sf = fptosi.i32 %sfv
    %t = add.i32 %ev, %sf
    %tot = add.i32 %t, %siv
    %ok = cmp_eq.i32 %tot, 259
    br %ok, done, f4
f4:
    ret 4
done:
    ret 0
.endproc
