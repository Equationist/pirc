; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Lightweight pointer-width-portable pure-PIR runtime for executing FreeBASIC
; programs under `pirc --interp`.
; Uses libc shims built into pirc's reference LIR interpreter (printf, putchar,
; malloc, calloc, free, memcpy, memmove, memset, memcmp, strlen, exit).

.type @__fb_rt_FBSTRING, struct
    .field ptr
    .field iptr
    .field iptr
.endtype

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c", signext
.proc extern @putchar (%ch: i32 signext) : i32, cc "c", signext
.proc extern @malloc (%sz: iptr) : ptr, cc "c"
.proc extern @calloc (%n: iptr, %sz: iptr) : ptr, cc "c"
.proc extern @free (%p: ptr) : void, cc "c"
.proc extern @strlen (%s: ptr) : iptr, cc "c"
.proc extern @memcmp (%a: ptr, %b: ptr, %n: iptr) : i32, cc "c", signext
.proc extern @exit (%code: i32 signext) : void, cc "c", noreturn

.rodata @__fb_rt_fmt_i32, align 1
    .bytes " %d\0"
.enddata
.rodata @__fb_rt_fmt_i32_neg, align 1
    .bytes "%d\0"
.enddata
.rodata @__fb_rt_fmt_i64, align 1
    .bytes " %lld\0"
.enddata
.rodata @__fb_rt_fmt_i64_neg, align 1
    .bytes "%lld\0"
.enddata
.rodata @__fb_rt_fmt_u32, align 1
    .bytes "%u\0"
.enddata
.rodata @__fb_rt_fmt_u64, align 1
    .bytes "%llu\0"
.enddata
.rodata @__fb_rt_fmt_f64, align 1
    .bytes " %g\0"
.enddata
.rodata @__fb_rt_fmt_f64_neg, align 1
    .bytes "%g\0"
.enddata
.rodata @__fb_rt_fmt_str, align 1
    .bytes "%s\0"
.enddata
.rodata @__fb_rt_str_true, align 1
    .bytes "true\0"
.enddata
.rodata @__fb_rt_str_false, align 1
    .bytes "false\0"
.enddata

.proc export @fb_Init (%argc: i32 signext, %argv: ptr, %lang: i32 signext) : void, cc "c"
entry:
    ret
.endproc

.proc export @fb_End (%errlevel: i32 signext) : void, cc "c"
entry:
    ret
.endproc

.proc @__fb_rt_print_mask (%mask: i32 signext) : void, cc "c"
entry:
    %is_nl = and.i32 %mask, 1
    %c1 = cmp_ne.i32 %is_nl, 0
    br %c1, do_nl, check_tab
do_nl:
    call @putchar(10)
    ret
check_tab:
    %is_tab = and.i32 %mask, 2
    %c2 = cmp_ne.i32 %is_tab, 0
    br %c2, do_tab, done
do_tab:
    call @putchar(9)
    ret
done:
    ret
.endproc

.proc export @fb_PrintVoid (%fnum: i32 signext, %mask: i32 signext) : void, cc "c"
entry:
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintInt (%fnum: i32 signext, %val: i32 signext, %mask: i32 signext) : void, cc "c"
entry:
    %neg = cmp_lt_s.i32 %val, 0
    %f_pos = addr @__fb_rt_fmt_i32
    %f_neg = addr @__fb_rt_fmt_i32_neg
    %fmt = select.ptr %neg, %f_neg, %f_pos
    call @printf(%fmt, %val: i32)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintUInt (%fnum: i32 signext, %val: i32 zeroext, %mask: i32 signext) : void, cc "c"
entry:
    %fmt = addr @__fb_rt_fmt_u32
    call @printf(%fmt, %val: i32)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintLongint (%fnum: i32 signext, %val: i64, %mask: i32 signext) : void, cc "c"
entry:
    %neg = cmp_lt_s.i64 %val, 0
    %f_pos = addr @__fb_rt_fmt_i64
    %f_neg = addr @__fb_rt_fmt_i64_neg
    %fmt = select.ptr %neg, %f_neg, %f_pos
    call @printf(%fmt, %val: i64)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintULongint (%fnum: i32 signext, %val: i64, %mask: i32 signext) : void, cc "c"
entry:
    %fmt = addr @__fb_rt_fmt_u64
    call @printf(%fmt, %val: i64)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintByte (%fnum: i32 signext, %val: i8 signext, %mask: i32 signext) : void, cc "c"
entry:
    %v32 = sext.i32 %val
    call @fb_PrintInt(%fnum, %v32, %mask)
    ret
.endproc

.proc export @fb_PrintUByte (%fnum: i32 signext, %val: i8 zeroext, %mask: i32 signext) : void, cc "c"
entry:
    %v32 = zext.i32 %val
    call @fb_PrintUInt(%fnum, %v32, %mask)
    ret
.endproc

.proc export @fb_PrintShort (%fnum: i32 signext, %val: i16 signext, %mask: i32 signext) : void, cc "c"
entry:
    %v32 = sext.i32 %val
    call @fb_PrintInt(%fnum, %v32, %mask)
    ret
.endproc

.proc export @fb_PrintUShort (%fnum: i32 signext, %val: i16 zeroext, %mask: i32 signext) : void, cc "c"
entry:
    %v32 = zext.i32 %val
    call @fb_PrintUInt(%fnum, %v32, %mask)
    ret
.endproc

.proc export @fb_PrintBool (%fnum: i32 signext, %val: i8 zeroext, %mask: i32 signext) : void, cc "c"
entry:
    %nz = cmp_ne.i8 %val, 0
    %st = addr @__fb_rt_str_true
    %sf = addr @__fb_rt_str_false
    %s = select.ptr %nz, %st, %sf
    %fmt = addr @__fb_rt_fmt_str
    call @printf(%fmt, %s: ptr)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintDouble (%fnum: i32 signext, %val: f64, %mask: i32 signext) : void, cc "c"
entry:
    %neg = fcmp_olt.f64 %val, f64:0x0000000000000000
    %f_pos = addr @__fb_rt_fmt_f64
    %f_neg = addr @__fb_rt_fmt_f64_neg
    %fmt = select.ptr %neg, %f_neg, %f_pos
    call @printf(%fmt, %val: f64)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintSingle (%fnum: i32 signext, %val: f32, %mask: i32 signext) : void, cc "c"
entry:
    %d = fpext.f64 %val
    call @fb_PrintDouble(%fnum, %d, %mask)
    ret
.endproc

.proc export @fb_PrintString (%fnum: i32 signext, %s: ptr, %mask: i32 signext) : void, cc "c"
entry:
    %ok = cmp_ne.ptr %s, null
    br %ok, has_desc, done
has_desc:
    %dp = field_ptr @__fb_rt_FBSTRING, %s, 0
    %p = load.ptr %dp, align 1
    %pok = cmp_ne.ptr %p, null
    br %pok, load_len, done
load_len:
    %lp = field_ptr @__fb_rt_FBSTRING, %s, 1
    %slen = load.iptr %lp, align 1
    jmp loop_hdr(0)
loop_hdr (%i: iptr):
    %cont = cmp_lt_s.iptr %i, %slen
    br %cont, loop_body, done
loop_body:
    %cp = ptr_add.iptr %p, %i
    %ch8 = load.i8 %cp, align 1
    %ch32 = zext.i32 %ch8
    call @putchar(%ch32)
    %ni = add.iptr %i, 1
    jmp loop_hdr(%ni)
done:
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintFixString (%fnum: i32 signext, %s: ptr, %mask: i32 signext) : void, cc "c"
entry:
    %ok = cmp_ne.ptr %s, null
    br %ok, do_print, done
do_print:
    %fmt = addr @__fb_rt_fmt_str
    call @printf(%fmt, %s: ptr)
    jmp done
done:
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc @__fb_rt_fbstring_sizeof () : iptr, cc "c"
entry:
    %arr = alloca array(2, @__fb_rt_FBSTRING)
    %p0 = ptrtoint.iptr %arr
    %p1p = elem_ptr @__fb_rt_FBSTRING, %arr, 1
    %p1 = ptrtoint.iptr %p1p
    %sz = sub.iptr %p1, %p0
    ret %sz
.endproc

.proc export @fb_StrAllocTempDescZEx (%s: ptr, %slen: iptr) : ptr, cc "c"
entry:
    %dsz = call @__fb_rt_fbstring_sizeof()
    %desc = call @calloc(1, %dsz)
    %p_data = field_ptr @__fb_rt_FBSTRING, %desc, 0
    store.ptr %s, %p_data, align 1
    %p_len = field_ptr @__fb_rt_FBSTRING, %desc, 1
    store.iptr %slen, %p_len, align 1
    %p_sz = field_ptr @__fb_rt_FBSTRING, %desc, 2
    store.iptr %slen, %p_sz, align 1
    ret %desc
.endproc

.proc export @fb_StrAllocTempDescZ (%s: ptr) : ptr, cc "c"
entry:
    %ok = cmp_ne.ptr %s, null
    br %ok, has_s, null_s
has_s:
    %slen = call @strlen(%s)
    %d = call @fb_StrAllocTempDescZEx(%s, %slen)
    ret %d
null_s:
    %d0 = call @fb_StrAllocTempDescZEx(null, 0)
    ret %d0
.endproc

.proc export @fb_StrAllocTempDescF (%s: ptr, %str_sz: iptr) : ptr, cc "c"
entry:
    %has_sz = cmp_gt_s.iptr %str_sz, 0
    br %has_sz, known_sz, unknown_sz
known_sz:
    %slen = sub.iptr %str_sz, 1
    %d1 = call @fb_StrAllocTempDescZEx(%s, %slen)
    ret %d1
unknown_sz:
    %d2 = call @fb_StrAllocTempDescZ(%s)
    ret %d2
.endproc

.proc export @fb_StrDelete (%s: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @fb_StrInit (%dst: ptr, %dst_sz: iptr, %src: ptr, %src_sz: iptr, %fill: i32 signext) : ptr, cc "c"
entry:
    %dst_ok = cmp_ne.ptr %dst, null
    br %dst_ok, check_src, ret_dst
check_src:
    %src_ok = cmp_ne.ptr %src, null
    br %src_ok, inspect_src, have_src(null, 0)
inspect_src:
    %is_fb_src = cmp_eq.iptr %src_sz, -1
    br %is_fb_src, from_fb, from_z
from_fb:
    %sp_ptr = field_ptr @__fb_rt_FBSTRING, %src, 0
    %sp = load.ptr %sp_ptr, align 1
    %sp_ok = cmp_ne.ptr %sp, null
    br %sp_ok, from_fb_nonnull, have_src(null, 0)
from_fb_nonnull:
    %slen_ptr = field_ptr @__fb_rt_FBSTRING, %src, 1
    %slen = load.iptr %slen_ptr, align 1
    jmp have_src(%sp, %slen)
from_z:
    %zlen = call @strlen(%src)
    %has_ssz = cmp_gt_s.iptr %src_sz, 0
    br %has_ssz, cap_src, have_src(%src, %zlen)
cap_src:
    %smax = sub.iptr %src_sz, 1
    %over = cmp_gt_s.iptr %zlen, %smax
    %capped = select.iptr %over, %smax, %zlen
    jmp have_src(%src, %capped)
have_src (%cp: ptr, %clen: iptr):
    %is_fb_dst = cmp_eq.iptr %dst_sz, -1
    br %is_fb_dst, dst_varlen, dst_fixed
dst_varlen:
    %alloc = add.iptr %clen, 1
    %buf = call @malloc(%alloc)
    %has_v = cmp_gt_s.iptr %clen, 0
    br %has_v, cp_varlen, term_varlen
cp_varlen:
    memcpy %buf, %cp, %clen, align 1
    jmp term_varlen
term_varlen:
    %endp = ptr_add.iptr %buf, %clen
    store.i8 0, %endp, align 1
    %dp0 = field_ptr @__fb_rt_FBSTRING, %dst, 0
    store.ptr %buf, %dp0, align 1
    %dp1 = field_ptr @__fb_rt_FBSTRING, %dst, 1
    store.iptr %clen, %dp1, align 1
    %dp2 = field_ptr @__fb_rt_FBSTRING, %dst, 2
    store.iptr %clen, %dp2, align 1
    ret %dst
dst_fixed:
    %has_dsz = cmp_gt_s.iptr %dst_sz, 0
    br %has_dsz, cap_dst, copy_fixed(%clen)
cap_dst:
    %dmax = sub.iptr %dst_sz, 1
    %dover = cmp_gt_s.iptr %clen, %dmax
    %dcapped = select.iptr %dover, %dmax, %clen
    jmp copy_fixed(%dcapped)
copy_fixed (%n: iptr):
    %has_n = cmp_gt_s.iptr %n, 0
    br %has_n, do_fix_cp, term_fixed
do_fix_cp:
    memmove %dst, %cp, %n, align 1
    jmp term_fixed
term_fixed:
    %fend = ptr_add.iptr %dst, %n
    store.i8 0, %fend, align 1
    %do_fill = cmp_ne.i32 %fill, 0
    br %do_fill, check_fill_sz, ret_dst
check_fill_sz:
    %after = add.iptr %n, 1
    %has_rem = cmp_lt_s.iptr %after, %dst_sz
    br %has_rem, pad_fixed, ret_dst
pad_fixed:
    %rem = sub.iptr %dst_sz, %after
    %pad_p = ptr_add.iptr %dst, %after
    memset %pad_p, 0, %rem, align 1
    jmp ret_dst
ret_dst:
    ret %dst
.endproc

.proc export @fb_StrAssign (%dst: ptr, %dst_sz: iptr, %src: ptr, %src_sz: iptr, %fill: i32 signext) : ptr, cc "c"
entry:
    %r = call @fb_StrInit(%dst, %dst_sz, %src, %src_sz, %fill)
    ret %r
.endproc

.proc export @fb_StrLen (%s: ptr, %sz: iptr) : iptr, cc "c"
entry:
    %ok = cmp_ne.ptr %s, null
    br %ok, nonnull, ret_zero
nonnull:
    %is_fb = cmp_eq.iptr %sz, -1
    br %is_fb, fb_len, z_len
fb_len:
    %lp = field_ptr @__fb_rt_FBSTRING, %s, 1
    %l = load.iptr %lp, align 1
    ret %l
z_len:
    %zl = call @strlen(%s)
    ret %zl
ret_zero:
    ret 0
.endproc

.proc export @fb_MemCopyClear (%dst: ptr, %dstlen: iptr, %src: ptr, %srclen: iptr) : void, cc "c"
entry:
    %c = cmp_lt_u.iptr %dstlen, %srclen
    %n = select.iptr %c, %dstlen, %srclen
    %has_n = cmp_ne.iptr %n, 0
    br %has_n, do_cp, check_pad
do_cp:
    memmove %dst, %src, %n, align 1
    jmp check_pad
check_pad:
    %rem = sub.iptr %dstlen, %n
    %has_r = cmp_ne.iptr %rem, 0
    br %has_r, do_pad, done
do_pad:
    %p = ptr_add.iptr %dst, %n
    memset %p, 0, %rem, align 1
    jmp done
done:
    ret
.endproc

; Pure-PIR IEEE-754 round-to-nearest-even helpers for CINT/CLNG/etc. under --interp
.proc export @nearbyint (%x: f64) : f64, cc "c", nounwind
entry:
    %ax = fabs.f64 %x
    %small = fcmp_olt.f64 %ax, f64:0x4330000000000000
    br %small, do_round, ret_orig
do_round:
    %s1 = fadd.f64 %ax, f64:0x4330000000000000
    %mag = fsub.f64 %s1, f64:0x4330000000000000
    %xb = bitcast.i64 %x
    %sign = and.i64 %xb, -9223372036854775808
    %mb = bitcast.i64 %mag
    %rb = or.i64 %mb, %sign
    %res = bitcast.f64 %rb
    ret %res
ret_orig:
    ret %x
.endproc

.proc export @nearbyintf (%x: f32) : f32, cc "c", nounwind
entry:
    %ax = fabs.f32 %x
    %small = fcmp_olt.f32 %ax, f32:0x4B000000
    br %small, do_round, ret_orig
do_round:
    %s1 = fadd.f32 %ax, f32:0x4B000000
    %mag = fsub.f32 %s1, f32:0x4B000000
    %xb = bitcast.i32 %x
    %sign = and.i32 %xb, -2147483648
    %mb = bitcast.i32 %mag
    %rb = or.i32 %mb, %sign
    %res = bitcast.f32 %rb
    ret %res
ret_orig:
    ret %x
.endproc
