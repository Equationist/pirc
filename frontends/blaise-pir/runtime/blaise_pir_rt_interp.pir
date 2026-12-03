// Minimal pure-PIR runtime for executing Blaise programs under `pirc --interp`.
// Uses only libc shims built into pirc's LIR interpreter (malloc/free/memcpy/
// memset/memcmp/printf/putchar/exit).

extern func @malloc(%sz: i64) -> ptr cc "c"
extern func @free(%p: ptr) -> void cc "c"
extern func @memcpy(%dst: ptr, %src: ptr, %n: i64) -> ptr cc "c"
extern func @memset(%dst: ptr, %c: i32, %n: i64) -> ptr cc "c"
extern func @memcmp(%a: ptr, %b: ptr, %n: i64) -> i32 cc "c"
extern func @printf(%fmt: ptr, ...) -> i32 cc "c"
extern func @putchar(%c: i32) -> i32 cc "c"
extern func @exit(%code: i32) -> void cc "c" noreturn

@__irt_fmt_i32 = data align 1 { "%d", i8 0 }
@__irt_fmt_i64 = data align 1 { "%lld", i8 0 }
@__irt_fmt_u64 = data align 1 { "%llu", i8 0 }
@__irt_fmt_f64 = data align 1 { "%.15g", i8 0 }
@__irt_str_true = data align 1 { "True", i8 0 }
@__irt_str_false = data align 1 { "False", i8 0 }

export func @_SetArgs(%argc: i32, %argv: ptr) -> void cc "c" {
.entry:
    ret
}

export func @_BlaiseInit() -> void cc "c" {
.entry:
    ret
}

export func @_Halt(%code: i32) -> void cc "c" noreturn {
.entry:
    call @exit(%code)
    unreachable
}

export func @_BlaiseGetMem(%sz: i64) -> ptr cc "c" {
.entry:
    %p = call @malloc(%sz)
    ret %p
}

export func @_BlaiseFreeMem(%p: ptr) -> void cc "c" {
.entry:
    call @free(%p)
    ret
}

export func @_SysWriteNewline(%fd: i32) -> void cc "c" {
.entry:
    %r = call @putchar(10)
    ret
}

export func @_SysWriteInt(%fd: i32, %n: i32) -> void cc "c" {
.entry:
    %f = addr @__irt_fmt_i32
    %r = call @printf(%f, %n)
    ret
}

export func @_SysWriteInt64(%fd: i32, %n: i64) -> void cc "c" {
.entry:
    %f = addr @__irt_fmt_i64
    %r = call @printf(%f, %n)
    ret
}

export func @_SysWriteUInt64(%fd: i32, %n: i64) -> void cc "c" {
.entry:
    %f = addr @__irt_fmt_u64
    %r = call @printf(%f, %n)
    ret
}

export func @_SysWriteDouble(%fd: i32, %v: f64) -> void cc "c" {
.entry:
    %f = addr @__irt_fmt_f64
    %r = call @printf(%f, %v)
    ret
}

export func @_SysWriteSingle(%fd: i32, %v: f32) -> void cc "c" {
.entry:
    %d = fpext.f64 %v
    %f = addr @__irt_fmt_f64
    %r = call @printf(%f, %d)
    ret
}

export func @_SysWriteBool(%fd: i32, %b: i8) -> void cc "c" {
.entry:
    %c = cmp_ne.i8 %b, 0
    br %c, .t, .f
.t:
    %st = addr @__irt_str_true
    %r1 = call @printf(%st)
    ret
.f:
    %sf = addr @__irt_str_false
    %r2 = call @printf(%sf)
    ret
}

export func @_SysWriteStr(%fd: i32, %s: ptr) -> void cc "c" {
.entry:
    %is_nil = cmp_eq.ptr %s, null
    br %is_nil, .done, .ok
.ok:
    %lp = ptr_add.i64 %s, -8
    %len = load.i64 %lp, align 8
    jmp .loop(0)
.loop(%i: i64):
    %lt = cmp_lt_s.i64 %i, %len
    br %lt, .body(%i), .done
.body(%j: i64):
    %cp = ptr_add.i64 %s, %j [inbounds]
    %ch = load.i8 %cp, align 1
    %c32 = zext.i32 %ch
    %r = call @putchar(%c32)
    %nj = add.i64 %j, 1
    jmp .loop(%nj)
.done:
    ret
}

export func @_StringLength(%s: ptr) -> i64 cc "c" {
.entry:
    %is_nil = cmp_eq.ptr %s, null
    br %is_nil, .z, .ok
.z:
    ret 0
.ok:
    %lp = ptr_add.i64 %s, -8
    %len = load.i64 %lp, align 8
    ret %len
}

export func @_StringAddRef(%s: ptr) -> void cc "c" {
.entry:
    %is_nil = cmp_eq.ptr %s, null
    br %is_nil, .done, .ok
.ok:
    %rp = ptr_add.i64 %s, -12
    %rc = load.i32 %rp, align 4
    %imm = cmp_lt_s.i32 %rc, 0
    br %imm, .done, .inc
.inc:
    %nrc = add.i32 %rc, 1
    store.i32 %nrc, %rp, align 4
    jmp .done
.done:
    ret
}

export func @_StringRelease(%s: ptr) -> void cc "c" {
.entry:
    %is_nil = cmp_eq.ptr %s, null
    br %is_nil, .done, .ok
.ok:
    %rp = ptr_add.i64 %s, -12
    %rc = load.i32 %rp, align 4
    %imm = cmp_lt_s.i32 %rc, 0
    br %imm, .done, .dec
.dec:
    %nrc = sub.i32 %rc, 1
    store.i32 %nrc, %rp, align 4
    %z = cmp_eq.i32 %nrc, 0
    br %z, .fr, .done
.fr:
    %base = ptr_add.i64 %s, -24
    call @free(%base)
    jmp .done
.done:
    ret
}

export func @_StringConcat(%a: ptr, %b: ptr) -> ptr cc "c" {
.entry:
    %la = call @_StringLength(%a)
    %lb = call @_StringLength(%b)
    %tot = add.i64 %la, %lb
    %z = cmp_eq.i64 %tot, 0
    br %z, .ret_nil, .alloc
.ret_nil:
    ret null
.alloc:
    %bsz0 = add.i64 %tot, 25
    %raw = call @malloc(%bsz0)
    %data = ptr_add.i64 %raw, 24 [inbounds]
    store.i64 %tot, %raw, align 8
    %p12 = ptr_add.i64 %raw, 12 [inbounds]
    store.i32 1, %p12, align 4
    %p16 = ptr_add.i64 %raw, 16 [inbounds]
    store.i64 %tot, %p16, align 8
    %has_a = cmp_gt_s.i64 %la, 0
    br %has_a, .cpy_a, .chk_b
.cpy_a:
    %m1 = call @memcpy(%data, %a, %la)
    jmp .chk_b
.chk_b:
    %has_b = cmp_gt_s.i64 %lb, 0
    br %has_b, .cpy_b, .nul
.cpy_b:
    %dst_b = ptr_add.i64 %data, %la [inbounds]
    %m2 = call @memcpy(%dst_b, %b, %lb)
    jmp .nul
.nul:
    %np = ptr_add.i64 %data, %tot [inbounds]
    store.i8 0, %np, align 1
    ret %data
}

export func @_StringEquals(%a: ptr, %b: ptr) -> i32 cc "c" {
.entry:
    %same = cmp_eq.ptr %a, %b
    br %same, .yes, .len_chk
.len_chk:
    %la = call @_StringLength(%a)
    %lb = call @_StringLength(%b)
    %eq = cmp_eq.i64 %la, %lb
    br %eq, .cmp_b, .no
.cmp_b:
    %z = cmp_eq.i64 %la, 0
    br %z, .yes, .mc
.mc:
    %r = call @memcmp(%a, %b, %la)
    %ok = cmp_eq.i32 %r, 0
    br %ok, .yes, .no
.yes:
    ret 1
.no:
    ret 0
}

export func @_DynArrayLength(%p: ptr) -> i64 cc "c" {
.entry:
    %is_nil = cmp_eq.ptr %p, null
    br %is_nil, .z, .ok
.z:
    ret 0
.ok:
    %lp = ptr_add.i64 %p, -8
    %len = load.i64 %lp, align 8
    ret %len
}

export func @_DynArrayAddRef(%p: ptr) -> void cc "c" {
.entry:
    %is_nil = cmp_eq.ptr %p, null
    br %is_nil, .done, .ok
.ok:
    %rp = ptr_add.i64 %p, -12
    %rc = load.i32 %rp, align 4
    %nrc = add.i32 %rc, 1
    store.i32 %nrc, %rp, align 4
    jmp .done
.done:
    ret
}

export func @_DynArrayRelease(%p: ptr) -> void cc "c" {
.entry:
    %is_nil = cmp_eq.ptr %p, null
    br %is_nil, .done, .ok
.ok:
    %rp = ptr_add.i64 %p, -12
    %rc = load.i32 %rp, align 4
    %nrc = sub.i32 %rc, 1
    store.i32 %nrc, %rp, align 4
    %z = cmp_eq.i32 %nrc, 0
    br %z, .fr, .done
.fr:
    %base = ptr_add.i64 %p, -32
    call @free(%base)
    jmp .done
.done:
    ret
}

export func @_DynArraySetLengthM(%old: ptr, %n: i64, %es: i32, %hk: ptr) -> ptr cc "c" {
.entry:
    %le0 = cmp_le_s.i64 %n, 0
    br %le0, .ret_nil, .alloc
.ret_nil:
    call @_DynArrayRelease(%old)
    ret null
.alloc:
    %es64 = sext.i64 %es
    %data_bytes = mul.i64 %n, %es64
    %tot = add.i64 %data_bytes, 32
    %raw = call @malloc(%tot)
    %z0 = call @memset(%raw, 0, %tot)
    %data = ptr_add.i64 %raw, 32 [inbounds]
    %hp = ptr_add.i64 %raw, 8 [inbounds]
    store.ptr %hk, %hp, align 8
    %rp = ptr_add.i64 %raw, 20 [inbounds]
    store.i32 1, %rp, align 4
    %lp = ptr_add.i64 %raw, 24 [inbounds]
    store.i64 %n, %lp, align 8
    %old_len = call @_DynArrayLength(%old)
    %lt = cmp_lt_s.i64 %old_len, %n
    %cp_n = select.i64 %lt, %old_len, %n
    %has_cp = cmp_gt_s.i64 %cp_n, 0
    br %has_cp, .do_cp, .done
.do_cp:
    %cb = mul.i64 %cp_n, %es64
    %m1 = call @memcpy(%data, %old, %cb)
    jmp .done
.done:
    call @_DynArrayRelease(%old)
    ret %data
}

export func @_ClassAlloc(%sz: i64, %cleanup: ptr) -> ptr cc "c" {
.entry:
    %tot = add.i64 %sz, 16
    %base = call @malloc(%tot)
    %z0 = call @memset(%base, 0, %tot)
    %cp = ptr_add.i64 %base, 8 [inbounds]
    store.ptr %cleanup, %cp, align 8
    %user = ptr_add.i64 %base, 16 [inbounds]
    ret %user
}

export func @_ClassAddRef(%p: ptr) -> void cc "c" {
.entry:
    %is_nil = cmp_eq.ptr %p, null
    br %is_nil, .done, .ok
.ok:
    %rp = ptr_add.i64 %p, -16
    %rc = load.i32 %rp, align 4
    %nrc = add.i32 %rc, 1
    store.i32 %nrc, %rp, align 4
    jmp .done
.done:
    ret
}

sig @__irt_cleanup_sig = (ptr) -> void cc "c"

export func @_ClassRelease(%p: ptr) -> void cc "c" {
.entry:
    %is_nil = cmp_eq.ptr %p, null
    br %is_nil, .done, .ok
.ok:
    %base = ptr_add.i64 %p, -16
    %rc = load.i32 %base, align 4
    %nrc = sub.i32 %rc, 1
    store.i32 %nrc, %base, align 4
    %z = cmp_eq.i32 %nrc, 0
    br %z, .dead, .done
.dead:
    store.i32 1073741823, %base, align 4
    %cp = ptr_add.i64 %base, 8 [inbounds]
    %fn = load.ptr %cp, align 8
    %has_fn = cmp_ne.ptr %fn, null
    br %has_fn, .call_cl, .do_free
.call_cl:
    call_indirect @__irt_cleanup_sig, %fn(%p)
    jmp .do_free
.do_free:
    call @free(%base)
    jmp .done
.done:
    ret
}

export func @_ClassFree(%p: ptr) -> void cc "c" {
.entry:
    call @_ClassRelease(%p)
    ret
}

export func @_ClassCreate(%ti: ptr) -> ptr cc "c" {
.entry:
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
}

export func @TObject_Destroy(%self: ptr) -> void cc "c" {
.entry:
    ret
}

export func @TObject_AfterConstruction(%self: ptr) -> void cc "c" {
.entry:
    ret
}

export func @TObject_ToString(%self: ptr) -> ptr cc "c" {
.entry:
    %vt = load.ptr %self, align 8
    %ti = load.ptr %vt, align 8
    %cnp = ptr_add.i64 %ti, 16 [inbounds]
    %cn = load.ptr %cnp, align 8
    call @_StringAddRef(%cn)
    ret %cn
}

export func @_IsInstance(%obj: ptr, %target: ptr) -> i32 cc "c" {
.entry:
    %n1 = cmp_eq.ptr %obj, null
    br %n1, .no, .start
.start:
    %vt = load.ptr %obj, align 8
    %ti = load.ptr %vt, align 8
    jmp .loop(%ti)
.loop(%cur: ptr):
    %is_nil = cmp_eq.ptr %cur, null
    br %is_nil, .no, .chk(%cur)
.chk(%c: ptr):
    %eq = cmp_eq.ptr %c, %target
    br %eq, .yes, .next(%c)
.next(%c2: ptr):
    %par = load.ptr %c2, align 8
    jmp .loop(%par)
.yes:
    ret 1
.no:
    ret 0
}

export func @_GetItab(%obj: ptr, %intf_ti: ptr) -> ptr cc "c" {
.entry:
    %n1 = cmp_eq.ptr %obj, null
    br %n1, .ret_nil, .start
.start:
    %vt = load.ptr %obj, align 8
    %ti = load.ptr %vt, align 8
    jmp .outer(%ti)
.outer(%cur: ptr):
    %is_nil = cmp_eq.ptr %cur, null
    br %is_nil, .ret_nil, .load_impl(%cur)
.load_impl(%c: ptr):
    %ip = ptr_add.i64 %c, 8 [inbounds]
    %impl = load.ptr %ip, align 8
    jmp .inner(%c, %impl)
.inner(%c2: ptr, %ent: ptr):
    %e_nil = cmp_eq.ptr %ent, null
    br %e_nil, .next_par(%c2), .chk_ent(%c2, %ent)
.chk_ent(%c3: ptr, %e2: ptr):
    %iti = load.ptr %e2, align 8
    %end_tbl = cmp_eq.ptr %iti, null
    br %end_tbl, .next_par(%c3), .cmp_iti(%c3, %e2, %iti)
.cmp_iti(%c4: ptr, %e3: ptr, %iti2: ptr):
    %hit = cmp_eq.ptr %iti2, %intf_ti
    br %hit, .found(%e3), .adv(%c4, %e3)
.found(%ef: ptr):
    %itp = ptr_add.i64 %ef, 8 [inbounds]
    %itab = load.ptr %itp, align 8
    ret %itab
.adv(%c5: ptr, %e4: ptr):
    %ne = ptr_add.i64 %e4, 16 [inbounds]
    jmp .inner(%c5, %ne)
.next_par(%c6: ptr):
    %par = load.ptr %c6, align 8
    jmp .outer(%par)
.ret_nil:
    ret null
}

export func @_ImplementsInterface(%obj: ptr, %intf_ti: ptr) -> i32 cc "c" {
.entry:
    %it = call @_GetItab(%obj, %intf_ti)
    %ok = cmp_ne.ptr %it, null
    %res = zext.i32 %ok
    ret %res
}

export func @_DivByZero() -> void cc "c" {
.entry:
    call @exit(200)
    unreachable
}

export func @_Raise_RangeError() -> void cc "c" noreturn {
.entry:
    call @exit(201)
    unreachable
}

export func @_Raise_InvalidCast() -> void cc "c" noreturn {
.entry:
    call @exit(219)
    unreachable
}

export func @_AbstractMethodError() -> void cc "c" noreturn {
.entry:
    call @exit(211)
    unreachable
}

export func @_BlaiseFMod(%x: f64, %y: f64) -> f64 cc "c" {
.entry:
    %q = fdiv.f64 %x, %y
    %t = trunc.f64 %q
    %p = fmul.f64 %t, %y
    %r = fsub.f64 %x, %p
    ret %r
}
