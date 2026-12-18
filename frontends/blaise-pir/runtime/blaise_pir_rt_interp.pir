; Minimal pure-PIR runtime for executing Blaise programs under `pirc --interp`.
; Uses only libc shims built into pirc's LIR interpreter (malloc/free/memcmp/
; printf/putchar/exit) and native PIR memory intrinsics (memcpy/memset).

.sig @__irt_cleanup_sig (ptr) : void, cc "c"
.sig @__irt_dyn_hook_sig (ptr, i64, i32 signext) : void, cc "c"
.sig @__irt_teardown_sig () : void, cc "c"

.data @__irt_program_teardown, ptr, align 8
    .ptr null
.enddata

.rodata @__irt_fmt_i32, align 1
    .bytes "%d"
    .i8 0
.enddata
.rodata @__irt_fmt_i64, align 1
    .bytes "%lld"
    .i8 0
.enddata
.rodata @__irt_fmt_u64, align 1
    .bytes "%llu"
    .i8 0
.enddata
.rodata @__irt_fmt_f64, align 1
    .bytes "%.15g"
    .i8 0
.enddata
.rodata @__irt_str_true, align 1
    .bytes "True"
    .i8 0
.enddata
.rodata @__irt_str_false, align 1
    .bytes "False"
    .i8 0
.enddata

.proc extern @malloc (%sz: i64) : ptr, cc "c"

.proc extern @free (%p: ptr) : void, cc "c"

.proc extern @memcmp (%a: ptr, %b: ptr, %n: i64) : i32, cc "c", signext

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c", signext

.proc extern @putchar (%c: i32 signext) : i32, cc "c", signext

.proc extern @exit (%code: i32 signext) : void, cc "c", noreturn

.proc export @_SetArgs (%argc: i32 signext, %argv: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @_BlaiseInit () : void, cc "c"
entry:
    ret
.endproc

.proc export @_SetProgramTeardown (%fn: ptr) : void, cc "c"
entry:
    %g = addr @__irt_program_teardown
    store.ptr %fn, %g, align 8
    ret
.endproc

.proc export @_RunProgramTeardown () : void, cc "c"
entry:
    %g = addr @__irt_program_teardown
    %fn = load.ptr %g, align 8
    store.ptr null, %g, align 8
    %nn = cmp_ne.ptr %fn, 0
    br %nn, run, done
run:
    call_indirect @__irt_teardown_sig, %fn()
    jmp done
done:
    ret
.endproc

.proc export @_HaltProgram (%code: i32 signext) : void, cc "c", noreturn
entry:
    call @_RunProgramTeardown()
    call @exit(%code)
    unreachable
.endproc

.proc export @_SetExceptionMessageHook (%hook: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @_Halt (%code: i32 signext) : void, cc "c", noreturn
entry:
    call @_HaltProgram(%code)
    unreachable
.endproc

.proc export @_BlaiseGetMem (%sz: i64) : ptr, cc "c"
entry:
    %p = call @malloc(%sz)
    ret %p
.endproc

.proc export @_BlaiseFreeMem (%p: ptr) : void, cc "c"
entry:
    call @free(%p)
    ret
.endproc

.proc export @_SysWriteNewline (%fd: i32 signext) : void, cc "c"
entry:
    %r = call @putchar(10)
    ret
.endproc

.proc export @_SysWriteInt (%fd: i32 signext, %n: i32 signext) : void, cc "c"
entry:
    %f = addr @__irt_fmt_i32
    %r = call @printf(%f, %n)
    ret
.endproc

.proc export @_SysWriteInt64 (%fd: i32 signext, %n: i64) : void, cc "c"
entry:
    %f = addr @__irt_fmt_i64
    %r = call @printf(%f, %n)
    ret
.endproc

.proc export @_SysWriteUInt64 (%fd: i32 signext, %n: i64) : void, cc "c"
entry:
    %f = addr @__irt_fmt_u64
    %r = call @printf(%f, %n)
    ret
.endproc

.proc export @_SysWriteDouble (%fd: i32 signext, %v: f64) : void, cc "c"
entry:
    %f = addr @__irt_fmt_f64
    %r = call @printf(%f, %v)
    ret
.endproc

.proc export @_SysWriteSingle (%fd: i32 signext, %v: f32) : void, cc "c"
entry:
    %d = fpext.f64 %v
    %f = addr @__irt_fmt_f64
    %r = call @printf(%f, %d)
    ret
.endproc

.proc export @_SysWriteBool (%fd: i32 signext, %b: i8 zeroext) : void, cc "c"
entry:
    %c = cmp_ne.i8 %b, 0
    br %c, t, f
t:
    %st = addr @__irt_str_true
    %r1 = call @printf(%st)
    ret
f:
    %sf = addr @__irt_str_false
    %r2 = call @printf(%sf)
    ret
.endproc

.proc export @_SysWriteStr (%fd: i32 signext, %s: ptr) : void, cc "c"
entry:
    %is_nil = cmp_eq.ptr %s, 0
    br %is_nil, done, ok
ok:
    %lp = ptr_add.i64 %s, -8
    %len = load.i64 %lp, align 8
    jmp loop(0)
loop (%i: i64):
    %lt = cmp_lt_s.i64 %i, %len
    br %lt, body(%i), done
body (%j: i64):
    %cp = ptr_add.i64 %s, %j [inbounds]
    %ch = load.i8 %cp, align 1
    %c32 = zext.i32 %ch
    %r = call @putchar(%c32)
    %nj = add.i64 %j, 1
    jmp loop(%nj)
done:
    ret
.endproc

.proc export @_StringLength (%s: ptr) : i64, cc "c"
entry:
    %is_nil = cmp_eq.ptr %s, 0
    br %is_nil, z, ok
z:
    ret 0
ok:
    %lp = ptr_add.i64 %s, -8
    %len = load.i64 %lp, align 8
    ret %len
.endproc

.proc export @_StringAddRef (%s: ptr) : void, cc "c"
entry:
    %is_nil = cmp_eq.ptr %s, 0
    br %is_nil, done, ok
ok:
    %rp = ptr_add.i64 %s, -12
    %rc = load.i32 %rp, align 4
    %imm = cmp_lt_s.i32 %rc, 0
    br %imm, done, inc
inc:
    %nrc = add.i32 %rc, 1
    store.i32 %nrc, %rp, align 4
    jmp done
done:
    ret
.endproc

.proc export @_StringRelease (%s: ptr) : void, cc "c"
entry:
    %is_nil = cmp_eq.ptr %s, 0
    br %is_nil, done, ok
ok:
    %rp = ptr_add.i64 %s, -12
    %rc = load.i32 %rp, align 4
    %imm = cmp_lt_s.i32 %rc, 0
    br %imm, done, dec
dec:
    %nrc = sub.i32 %rc, 1
    store.i32 %nrc, %rp, align 4
    %z = cmp_le_s.i32 %nrc, 0
    br %z, fr, done
fr:
    %base = ptr_add.i64 %s, -24
    call @free(%base)
    jmp done
done:
    ret
.endproc

.proc export @_StringConcat (%a: ptr, %b: ptr) : ptr, cc "c"
entry:
    %la = call @_StringLength(%a)
    %lb = call @_StringLength(%b)
    %tot = add.i64 %la, %lb
    %z = cmp_eq.i64 %tot, 0
    br %z, ret_nil, alloc
ret_nil:
    ret 0
alloc:
    %bsz0 = add.i64 %tot, 25
    %raw = call @malloc(%bsz0)
    %data = ptr_add.i64 %raw, 24 [inbounds]
    store.i64 %tot, %raw, align 8
    %p12 = ptr_add.i64 %raw, 12 [inbounds]
    store.i32 0, %p12, align 4
    %p16 = ptr_add.i64 %raw, 16 [inbounds]
    store.i64 %tot, %p16, align 8
    %has_a = cmp_gt_s.i64 %la, 0
    br %has_a, cpy_a, chk_b
cpy_a:
    memcpy %data, %a, %la, align 1
    jmp chk_b
chk_b:
    %has_b = cmp_gt_s.i64 %lb, 0
    br %has_b, cpy_b, nul
cpy_b:
    %dst_b = ptr_add.i64 %data, %la [inbounds]
    memcpy %dst_b, %b, %lb, align 1
    jmp nul
nul:
    %np = ptr_add.i64 %data, %tot [inbounds]
    store.i8 0, %np, align 1
    ret %data
.endproc

.proc export @_StringEquals (%a: ptr, %b: ptr) : i32, cc "c", signext
entry:
    %same = cmp_eq.ptr %a, %b
    br %same, yes, len_chk
len_chk:
    %la = call @_StringLength(%a)
    %lb = call @_StringLength(%b)
    %eq = cmp_eq.i64 %la, %lb
    br %eq, cmp_b, no
cmp_b:
    %z = cmp_eq.i64 %la, 0
    br %z, yes, mc
mc:
    %r = call @memcmp(%a, %b, %la)
    %ok = cmp_eq.i32 %r, 0
    br %ok, yes, no
yes:
    ret 1
no:
    ret 0
.endproc

.proc export @_DynArrayLength (%p: ptr) : i64, cc "c"
entry:
    %is_nil = cmp_eq.ptr %p, 0
    br %is_nil, z, ok
z:
    ret 0
ok:
    %lp = ptr_add.i64 %p, -8
    %len = load.i64 %lp, align 8
    ret %len
.endproc

.proc export @_DynArrayAddRef (%p: ptr) : void, cc "c"
entry:
    %is_nil = cmp_eq.ptr %p, 0
    br %is_nil, done, ok
ok:
    %rp = ptr_add.i64 %p, -12
    %rc = load.i32 %rp, align 4
    %imm = cmp_lt_s.i32 %rc, 0
    br %imm, done, inc
inc:
    %nrc = add.i32 %rc, 1
    store.i32 %nrc, %rp, align 4
    jmp done
done:
    ret
.endproc

.proc export @_DynArrayRelease (%p: ptr) : void, cc "c"
entry:
    %is_nil = cmp_eq.ptr %p, 0
    br %is_nil, done, ok
ok:
    %rp = ptr_add.i64 %p, -12
    %rc = load.i32 %rp, align 4
    %imm = cmp_lt_s.i32 %rc, 0
    br %imm, done, dec
dec:
    %nrc = sub.i32 %rc, 1
    store.i32 %nrc, %rp, align 4
    %z = cmp_le_s.i32 %nrc, 0
    br %z, fr, done
fr:
    %hp = ptr_add.i64 %p, -24
    %hk = load.ptr %hp, align 8
    %lp = ptr_add.i64 %p, -8
    %len = load.i64 %lp, align 8
    %has_hk = cmp_ne.ptr %hk, 0
    %has_len = cmp_gt_s.i64 %len, 0
    %run_hk = and.i8 %has_hk, %has_len
    br %run_hk, call_hk, do_free
call_hk:
    call_indirect @__irt_dyn_hook_sig, %hk(%p, %len, 0)
    jmp do_free
do_free:
    %base = ptr_add.i64 %p, -32
    call @free(%base)
    jmp done
done:
    ret
.endproc

.proc export @_DynArraySetLengthM (%old: ptr, %n: i64, %es: i32 signext, %hk: ptr) : ptr, cc "c"
entry:
    %le0 = cmp_le_s.i64 %n, 0
    br %le0, ret_nil, chk_hk
ret_nil:
    call @_DynArrayRelease(%old)
    ret 0
chk_hk:
    %hk_nil = cmp_eq.ptr %hk, 0
    %old_nn = cmp_ne.ptr %old, 0
    %inherit = and.i8 %hk_nil, %old_nn
    br %inherit, load_hk, alloc(%hk)
load_hk:
    %ohp = ptr_add.i64 %old, -24
    %ohk = load.ptr %ohp, align 8
    jmp alloc(%ohk)
alloc (%eff_hk: ptr):
    %es64 = sext.i64 %es
    %data_bytes = mul.i64 %n, %es64
    %tot = add.i64 %data_bytes, 32
    %raw = call @malloc(%tot)
    memset %raw, 0, %tot, align 1
    %data = ptr_add.i64 %raw, 32 [inbounds]
    %hp = ptr_add.i64 %raw, 8 [inbounds]
    store.ptr %eff_hk, %hp, align 8
    %rp = ptr_add.i64 %raw, 20 [inbounds]
    store.i32 1, %rp, align 4
    %lp = ptr_add.i64 %raw, 24 [inbounds]
    store.i64 %n, %lp, align 8
    %old_len = call @_DynArrayLength(%old)
    %lt = cmp_lt_s.i64 %old_len, %n
    %cp_n = select.i64 %lt, %old_len, %n
    %has_cp = cmp_gt_s.i64 %cp_n, 0
    br %has_cp, do_cp, done
do_cp:
    %cb = mul.i64 %cp_n, %es64
    memcpy %data, %old, %cb, align 1
    %has_hk = cmp_ne.ptr %eff_hk, 0
    br %has_hk, retain_el, done
retain_el:
    call_indirect @__irt_dyn_hook_sig, %eff_hk(%data, %cp_n, 1)
    jmp done
done:
    call @_DynArrayRelease(%old)
    ret %data
.endproc

.proc export @_DynElemsString (%data: ptr, %count: i64, %retain: i32 signext) : void, cc "c"
entry:
    jmp loop(0)
loop (%i: i64):
    %lt = cmp_lt_s.i64 %i, %count
    br %lt, body(%i), done
body (%j: i64):
    %off = mul.i64 %j, 8
    %ep = ptr_add.i64 %data, %off [inbounds]
    %el = load.ptr %ep, align 8
    %is_ret = cmp_ne.i32 %retain, 0
    br %is_ret, do_ret(%j, %el), do_rel(%j, %el)
do_ret (%jr: i64, %elr: ptr):
    call @_StringAddRef(%elr)
    %nj1 = add.i64 %jr, 1
    jmp loop(%nj1)
do_rel (%jd: i64, %eld: ptr):
    call @_StringRelease(%eld)
    %nj2 = add.i64 %jd, 1
    jmp loop(%nj2)
done:
    ret
.endproc

.proc export @_DynElemsClass (%data: ptr, %count: i64, %retain: i32 signext) : void, cc "c"
entry:
    jmp loop(0)
loop (%i: i64):
    %lt = cmp_lt_s.i64 %i, %count
    br %lt, body(%i), done
body (%j: i64):
    %off = mul.i64 %j, 8
    %ep = ptr_add.i64 %data, %off [inbounds]
    %el = load.ptr %ep, align 8
    %is_ret = cmp_ne.i32 %retain, 0
    br %is_ret, do_ret(%j, %el), do_rel(%j, %el)
do_ret (%jr: i64, %elr: ptr):
    call @_ClassAddRef(%elr)
    %nj1 = add.i64 %jr, 1
    jmp loop(%nj1)
do_rel (%jd: i64, %eld: ptr):
    call @_ClassRelease(%eld)
    %nj2 = add.i64 %jd, 1
    jmp loop(%nj2)
done:
    ret
.endproc

.proc export @_DynElemsDynArray (%data: ptr, %count: i64, %retain: i32 signext) : void, cc "c"
entry:
    jmp loop(0)
loop (%i: i64):
    %lt = cmp_lt_s.i64 %i, %count
    br %lt, body(%i), done
body (%j: i64):
    %off = mul.i64 %j, 8
    %ep = ptr_add.i64 %data, %off [inbounds]
    %el = load.ptr %ep, align 8
    %is_ret = cmp_ne.i32 %retain, 0
    br %is_ret, do_ret(%j, %el), do_rel(%j, %el)
do_ret (%jr: i64, %elr: ptr):
    call @_DynArrayAddRef(%elr)
    %nj1 = add.i64 %jr, 1
    jmp loop(%nj1)
do_rel (%jd: i64, %eld: ptr):
    call @_DynArrayRelease(%eld)
    %nj2 = add.i64 %jd, 1
    jmp loop(%nj2)
done:
    ret
.endproc

.proc export @_DynElemsIntf (%data: ptr, %count: i64, %retain: i32 signext) : void, cc "c"
entry:
    jmp loop(0)
loop (%i: i64):
    %lt = cmp_lt_s.i64 %i, %count
    br %lt, body(%i), done
body (%j: i64):
    %off = mul.i64 %j, 16
    %ep = ptr_add.i64 %data, %off [inbounds]
    %el = load.ptr %ep, align 8
    %is_ret = cmp_ne.i32 %retain, 0
    br %is_ret, do_ret(%j, %el), do_rel(%j, %el)
do_ret (%jr: i64, %elr: ptr):
    call @_ClassAddRef(%elr)
    %nj1 = add.i64 %jr, 1
    jmp loop(%nj1)
do_rel (%jd: i64, %eld: ptr):
    call @_ClassRelease(%eld)
    %nj2 = add.i64 %jd, 1
    jmp loop(%nj2)
done:
    ret
.endproc

.proc export @_DynElemsRefEnv (%data: ptr, %count: i64, %retain: i32 signext) : void, cc "c"
entry:
    jmp loop(0)
loop (%i: i64):
    %lt = cmp_lt_s.i64 %i, %count
    br %lt, body(%i), done
body (%j: i64):
    %off = mul.i64 %j, 16
    %ep0 = ptr_add.i64 %data, %off [inbounds]
    %ep = ptr_add.i64 %ep0, 8 [inbounds]
    %el = load.ptr %ep, align 8
    %is_ret = cmp_ne.i32 %retain, 0
    br %is_ret, do_ret(%j, %el), do_rel(%j, %el)
do_ret (%jr: i64, %elr: ptr):
    call @_ClassAddRef(%elr)
    %nj1 = add.i64 %jr, 1
    jmp loop(%nj1)
do_rel (%jd: i64, %eld: ptr):
    call @_ClassRelease(%eld)
    %nj2 = add.i64 %jd, 1
    jmp loop(%nj2)
done:
    ret
.endproc

.proc export @_ClassAlloc (%sz: i64, %cleanup: ptr) : ptr, cc "c"
entry:
    %tot = add.i64 %sz, 16
    %base = call @malloc(%tot)
    memset %base, 0, %tot, align 1
    %cp = ptr_add.i64 %base, 8 [inbounds]
    store.ptr %cleanup, %cp, align 8
    %user = ptr_add.i64 %base, 16 [inbounds]
    ret %user
.endproc

.proc export @_ClassAddRef (%p: ptr) : void, cc "c"
entry:
    %is_nil = cmp_eq.ptr %p, 0
    br %is_nil, done, ok
ok:
    %rp = ptr_add.i64 %p, -16
    %rc = load.i32 %rp, align 4
    %nrc = add.i32 %rc, 1
    store.i32 %nrc, %rp, align 4
    jmp done
done:
    ret
.endproc

.proc export @_ClassRelease (%p: ptr) : void, cc "c"
entry:
    %is_nil = cmp_eq.ptr %p, 0
    br %is_nil, done, ok
ok:
    %base = ptr_add.i64 %p, -16
    %rc = load.i32 %base, align 4
    %nrc = sub.i32 %rc, 1
    store.i32 %nrc, %base, align 4
    %z = cmp_eq.i32 %nrc, 0
    br %z, dead, done
dead:
    store.i32 1073741823, %base, align 4
    %cp = ptr_add.i64 %base, 8 [inbounds]
    %fn = load.ptr %cp, align 8
    %has_fn = cmp_ne.ptr %fn, 0
    br %has_fn, call_cl, do_free
call_cl:
    call_indirect @__irt_cleanup_sig, %fn(%p)
    jmp do_free
do_free:
    call @free(%base)
    jmp done
done:
    ret
.endproc

.proc export @_ClassFree (%p: ptr) : void, cc "c"
entry:
    call @_ClassRelease(%p)
    ret
.endproc

.proc export @_ClassCreate (%ti: ptr) : ptr, cc "c"
entry:
    %szp = ptr_add.i64 %ti, 32 [inbounds]
    %sz = load.i64 %szp, align 8
    %clp = ptr_add.i64 %ti, 40 [inbounds]
    %cl = load.ptr %clp, align 8
    %vtp = ptr_add.i64 %ti, 48 [inbounds]
    %vt = load.ptr %vtp, align 8
    %u = call @_ClassAlloc(%sz, %cl)
    store.ptr %vt, %u, align 8
    call @_ClassAddRef(%u)
    ret %u
.endproc

.proc export @TObject_Destroy (%self: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @TObject_AfterConstruction (%self: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @TObject_ToString (%self: ptr) : ptr, cc "c"
entry:
    %vt = load.ptr %self, align 8
    %ti = load.ptr %vt, align 8
    %cnp = ptr_add.i64 %ti, 16 [inbounds]
    %cn = load.ptr %cnp, align 8
    call @_StringAddRef(%cn)
    ret %cn
.endproc

.proc export @_IsInstance (%obj: ptr, %target: ptr) : i32, cc "c", signext
entry:
    %n1 = cmp_eq.ptr %obj, 0
    br %n1, no, start
start:
    %vt = load.ptr %obj, align 8
    %ti = load.ptr %vt, align 8
    jmp loop(%ti)
loop (%cur: ptr):
    %is_nil = cmp_eq.ptr %cur, 0
    br %is_nil, no, chk(%cur)
chk (%c: ptr):
    %eq = cmp_eq.ptr %c, %target
    br %eq, yes, next(%c)
next (%c2: ptr):
    %par = load.ptr %c2, align 8
    jmp loop(%par)
yes:
    ret 1
no:
    ret 0
.endproc

.proc export @_GetItab (%obj: ptr, %intf_ti: ptr) : ptr, cc "c"
entry:
    %n1 = cmp_eq.ptr %obj, 0
    br %n1, ret_nil, start
start:
    %vt = load.ptr %obj, align 8
    %ti = load.ptr %vt, align 8
    jmp outer(%ti)
outer (%cur: ptr):
    %is_nil = cmp_eq.ptr %cur, 0
    br %is_nil, ret_nil, load_impl(%cur)
load_impl (%c: ptr):
    %ip = ptr_add.i64 %c, 8 [inbounds]
    %impl = load.ptr %ip, align 8
    jmp inner(%c, %impl)
inner (%c2: ptr, %ent: ptr):
    %e_nil = cmp_eq.ptr %ent, 0
    br %e_nil, next_par(%c2), chk_ent(%c2, %ent)
chk_ent (%c3: ptr, %e2: ptr):
    %iti = load.ptr %e2, align 8
    %end_tbl = cmp_eq.ptr %iti, 0
    br %end_tbl, next_par(%c3), walk_it(%c3, %e2, %iti)
walk_it (%c4: ptr, %e3: ptr, %itc: ptr):
    %it_nil = cmp_eq.ptr %itc, 0
    br %it_nil, adv(%c4, %e3), cmp_iti(%c4, %e3, %itc)
cmp_iti (%c7: ptr, %e5: ptr, %iti2: ptr):
    %hit = cmp_eq.ptr %iti2, %intf_ti
    br %hit, found(%e5), next_it(%c7, %e5, %iti2)
next_it (%c8: ptr, %e6: ptr, %iti3: ptr):
    %it_par = load.ptr %iti3, align 8
    jmp walk_it(%c8, %e6, %it_par)
found (%ef: ptr):
    %itp = ptr_add.i64 %ef, 8 [inbounds]
    %itab = load.ptr %itp, align 8
    ret %itab
adv (%c5: ptr, %e4: ptr):
    %ne = ptr_add.i64 %e4, 16 [inbounds]
    jmp inner(%c5, %ne)
next_par (%c6: ptr):
    %par = load.ptr %c6, align 8
    jmp outer(%par)
ret_nil:
    ret 0
.endproc

.proc export @_ImplementsInterface (%obj: ptr, %intf_ti: ptr) : i32, cc "c", signext
entry:
    %it = call @_GetItab(%obj, %intf_ti)
    %ok = cmp_ne.ptr %it, 0
    %res = zext.i32 %ok
    ret %res
.endproc

.proc export @_DivByZero () : void, cc "c"
entry:
    call @exit(200)
    unreachable
.endproc

.proc export @_Raise_RangeError () : void, cc "c", noreturn
entry:
    call @exit(201)
    unreachable
.endproc

.proc export @_Raise_InvalidCast () : void, cc "c", noreturn
entry:
    call @exit(219)
    unreachable
.endproc

.proc export @_AbstractMethodError () : void, cc "c", noreturn
entry:
    call @exit(211)
    unreachable
.endproc

.proc export @_BlaiseFMod (%x: f64, %y: f64) : f64, cc "c"
entry:
    %q = fdiv.f64 %x, %y
    %t = ftrunc.f64 %q
    %p = fmul.f64 %t, %y
    %r = fsub.f64 %x, %p
    ret %r
.endproc
