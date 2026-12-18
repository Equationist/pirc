; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Lightweight pure-PIR v1.0.0 runtime for `hare-pir --interp` (`pirc --interp`).

.proc extern @malloc (i64) : ptr, cc "c"
.proc extern @realloc (ptr, i64) : ptr, cc "c"
.proc extern @free (ptr) : void, cc "c"
.proc extern @memcmp (ptr, ptr, i64) : i32, cc "c", signext
.proc extern @abort () : void, cc "c"

.proc export @"rt.abort" (%path: ptr, %line: i64, %col: i64, %msg: byval(@__hare_str) noalias) : void, cc "c"
entry:
    call @abort()
    trap
.endproc

.proc export @"rt.abort_fixed" (%path: ptr, %line: i64, %col: i64, %reason: i64) : void, cc "c"
entry:
    call @abort()
    trap
.endproc

.proc export @"rt.malloc" (%n: i64) : ptr, cc "c"
entry:
    %is_zero = cmp_eq.i64 %n, 0
    %sz = select.i64 %is_zero, 1, %n
    %p = call @malloc(%sz)
    ret %p
.endproc

.proc export @"rt.free" (%p: ptr) : void, cc "c"
entry:
    call @free(%p)
    ret
.endproc

.proc export @"rt.memcpy" (%dst: ptr, %src: ptr, %n: i64) : void, cc "c"
entry:
    memcpy %dst, %src, %n, align 1
    ret
.endproc

.proc export @"rt.memmove" (%dst: ptr, %src: ptr, %n: i64) : void, cc "c"
entry:
    memmove %dst, %src, %n, align 1
    ret
.endproc

.proc export @"rt.memset" (%dst: ptr, %val: i8 zeroext, %n: i64) : void, cc "c"
entry:
    memset %dst, %val, %n, align 1
    ret
.endproc

.proc export @"rt.strcmp" (%a: byval(@__hare_str) noalias, %b: byval(@__hare_str) noalias) : i8, cc "c", zeroext
entry:
    %al_p = ptr_add.i64 %a, 8
    %bl_p = ptr_add.i64 %b, 8
    %alen = load.i64 %al_p, align 8
    %blen = load.i64 %bl_p, align 8
    %len_eq = cmp_eq.i64 %alen, %blen
    br %len_eq, check_zero, ret_false
check_zero:
    %is_z = cmp_eq.i64 %alen, 0
    br %is_z, ret_true, do_cmp
do_cmp:
    %ad = load.ptr %a, align 8
    %bd = load.ptr %b, align 8
    %rc = call @memcmp(%ad, %bd, %alen)
    %eq = cmp_eq.i32 %rc, 0
    ret %eq
ret_true:
    ret 1
ret_false:
    ret 0
.endproc

.proc export @"rt.ensure" (%s: ptr, %membsz: i64) : i8, cc "c", zeroext
entry:
    %len_p = ptr_add.i64 %s, 8
    %cap_p = ptr_add.i64 %s, 16
    %len = load.i64 %len_p, align 8
    %cap0 = load.i64 %cap_p, align 8
    %ok0 = cmp_ge_u.i64 %cap0, %len
    br %ok0, ret_ok, grow_loop(%cap0)
grow_loop (%cap: i64):
    %done = cmp_ge_u.i64 %cap, %len
    br %done, check_mul(%cap), step(%cap)
step (%c: i64):
    %cz = cmp_eq.i64 %c, 0
    br %cz, set_to_len, double_cap(%c)
set_to_len:
    jmp grow_loop(%len)
double_cap (%dc: i64):
    %cap_ovf = cmp_gt_u.i64 %dc, 9223372036854775807
    br %cap_ovf, abort_ovf, do_double(%dc)
do_double (%dd: i64):
    %dbl = shl.i64 %dd, 1
    jmp grow_loop(%dbl)
abort_ovf:
    call @abort()
    trap
check_mul (%newcap: i64):
    %mz = cmp_eq.i64 %membsz, 0
    br %mz, free_empty(%newcap), check_div(%newcap)
check_div (%mc: i64):
    %maxcap = div_u.i64 18446744073709551615, %membsz
    %mul_ovf = cmp_gt_u.i64 %mc, %maxcap
    br %mul_ovf, ret_fail, do_realloc(%mc)
do_realloc (%rcap: i64):
    %bytes = mul.i64 %rcap, %membsz
    %bz = cmp_eq.i64 %bytes, 0
    br %bz, free_empty(%rcap), call_realloc(%rcap, %bytes)
free_empty (%fc: i64):
    %old0 = load.ptr %s, align 8
    call @free(%old0)
    store.ptr null, %s, align 8
    store.i64 %fc, %cap_p, align 8
    ret 1
call_realloc (%rc: i64, %nb: i64):
    %old = load.ptr %s, align 8
    %nd = call @realloc(%old, %nb)
    %isnull = cmp_eq.ptr %nd, null
    br %isnull, ret_fail, save_ptr(%rc, %nd)
save_ptr (%sc: i64, %p: ptr):
    store.ptr %p, %s, align 8
    store.i64 %sc, %cap_p, align 8
    ret 1
ret_ok:
    ret 1
ret_fail:
    ret 0
.endproc

.proc export @"rt.unensure" (%s: ptr, %membsz: i64) : void, cc "c"
entry:
    %len_p = ptr_add.i64 %s, 8
    %cap_p = ptr_add.i64 %s, 16
    %len = load.i64 %len_p, align 8
    %cap0 = load.i64 %cap_p, align 8
    %le = cmp_le_u.i64 %cap0, %len
    br %le, done, shrink_loop(%cap0)
shrink_loop (%cap: i64):
    %gt = cmp_gt_u.i64 %cap, %len
    br %gt, halve(%cap), finish(%cap)
halve (%c: i64):
    %hc = shr.i64 %c, 1
    jmp shrink_loop(%hc)
finish (%c2: i64):
    %shl_ovf = cmp_gt_u.i64 %c2, 9223372036854775807
    br %shl_ovf, done, finish_double(%c2)
finish_double (%c3: i64):
    %nc = shl.i64 %c3, 1
    %noshrink = cmp_ge_u.i64 %nc, %cap0
    br %noshrink, done, apply(%nc)
apply (%ac: i64):
    %bytes, %mul_ovf = mul_ovf_u.i64 %ac, %membsz
    br %mul_ovf, done, check_zero(%ac, %bytes)
check_zero (%zc: i64, %zb: i64):
    %bz = cmp_eq.i64 %zb, 0
    br %bz, free_empty(%zc), do_realloc(%zc, %zb)
free_empty (%fc: i64):
    %old0 = load.ptr %s, align 8
    call @free(%old0)
    store.ptr null, %s, align 8
    store.i64 %fc, %cap_p, align 8
    ret
do_realloc (%rc: i64, %nb: i64):
    %old = load.ptr %s, align 8
    %nd = call @realloc(%old, %nb)
    %nn = cmp_ne.ptr %nd, null
    br %nn, save_ptr(%rc, %nd), done
save_ptr (%sc: i64, %p: ptr):
    store.ptr %p, %s, align 8
    store.i64 %sc, %cap_p, align 8
    ret
done:
    ret
.endproc
