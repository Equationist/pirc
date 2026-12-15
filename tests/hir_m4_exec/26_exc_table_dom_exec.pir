; MODE: HIR
; EXPECT_RET: 0
; Regression for LOW-12: pre-invoke SSA values (entry body & loop block params) used directly in .catch.
.target "aarch64-apple-darwin"

.proc @may_throw (%n: i32) : i32, cc "c"
entry:
    %c = cmp_eq.i32 %n, 2
    br %c, do_throw, ok
do_throw:
    %tag = inttoptr.ptr 99
    resume %tag
ok:
    %r = add.i32 %n, 1
    ret %r
.endproc

.proc @test_dom (%a: i32) : i32, cc "c"
entry:
    %x = add.i32 %a, 10
    jmp loop(0, 0)
loop (%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, 5
    br %done, exit, body
body:
    %cur = add.i32 %acc, %i
    invoke @may_throw(%i), then after(ret), unwind catch(exn)
after (%v: i32):
    %next_i = add.i32 %i, 1
    %next_acc = add.i32 %cur, %v
    jmp loop(%next_i, %next_acc)
catch (%e: ptr):
    %s1 = add.i32 %x, %i
    %s2 = add.i32 %s1, %cur
    ret %s2
exit:
    ret %acc
.endproc

.proc export @main () : i32, cc "c"
entry:
    %r = call @test_dom(5)
    %ok = cmp_eq.i32 %r, 23
    %rc = select.i32 %ok, 0, 42
    ret %rc
.endproc
