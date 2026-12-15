; OPT_LEVEL: -O2
; EXPECT_RET: 42
; EXPECT_IN_LOOP: addr @tls_alias
; EXPECT_LIR_CONTAINS: alloca.ptr 4
; EXPECT_LIR_CONTAINS: alloca.ptr 8
; Regression (B1-4 + B2-4): pir_op_is_tls_sym and pir_mod_find_func must resolve
; PirAlias chains, and pir_call_is_returns_twice must check PIR_OP_CALL_INDIRECT
; and sig_id attributes.
.target "aarch64-apple-darwin"

.sig @RtSig (i32) : i32, nounwind, returns_twice

.tls @tls_var, i32, align 4
    .i32 7
.enddata

.alias @tls_alias, @tls_var
.alias @rt_alias, @rt_target

.proc @rt_target (%x: i32) : i32, nounwind, noinline, returns_twice
entry:
    ret %x
.endproc

.proc export @no_speculate_tls_alias (%n: i32, %fallback: ptr) : ptr, cc "c", nounwind, noinline
entry:
    jmp loop(0, %fallback)
loop (%i: i32, %acc: ptr):
    %done = cmp_ge_s.i32 %i, %n
    br %done, exit, body
body:
    %p = addr @tls_alias
    %ni = add.i32 %i, 1
    jmp loop(%ni, %p)
exit:
    ret %acc
.endproc

.proc @with_rt_alias (%x: i32) : i32, nounwind, noinline
entry:
    %slot = alloca.ptr 4, align 4
    store.i32 %x, %slot, align 4
    %t = call @rt_alias(2)
    %v = load.i32 %slot, align 4
    %s = add.i32 %v, %t
    ret %s
.endproc

.proc @with_rt_indirect (%fp: ptr, %x: i32) : i32, nounwind, noinline
entry:
    %slot = alloca.ptr 8, align 8
    store.i32 %x, %slot, align 4
    %t = call_indirect @RtSig, %fp(20)
    %v = load.i32 %slot, align 4
    %s = add.i32 %v, %t
    ret %s
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %buf = alloca.ptr 8, align 8
    %p = call @no_speculate_tls_alias(0, %buf)
    %eq = cmp_eq.ptr %p, %buf
    %a = call @with_rt_alias(10)
    %fp = addr @rt_target
    %b = call @with_rt_indirect(%fp, 10)
    %sum = add.i32 %a, %b
    %r = select.i32 %eq, %sum, 0
    ret %r
.endproc
