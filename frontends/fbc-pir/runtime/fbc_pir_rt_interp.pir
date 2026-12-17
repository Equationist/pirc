; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Lightweight pure-PIR runtime for executing FreeBASIC programs under `pirc --interp`.
; Uses libc shims built into pirc's reference LIR interpreter (printf, puts, malloc, calloc,
; free, memcpy, memmove, memset, memcmp, strlen, exit).

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c", signext
.proc extern @putchar (%ch: i32 signext) : i32, cc "c", signext
.proc extern @malloc (%sz: i64) : ptr, cc "c"
.proc extern @calloc (%n: i64, %sz: i64) : ptr, cc "c"
.proc extern @free (%p: ptr) : void, cc "c"
.proc extern @strlen (%s: ptr) : i64, cc "c"
.proc extern @memcmp (%a: ptr, %b: ptr, %n: i64) : i32, cc "c", signext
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
    .bytes " %u\0"
.enddata
.rodata @__fb_rt_fmt_u64, align 1
    .bytes " %llu\0"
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

.proc export @fb_Init (%argc: i32, %argv: ptr, %lang: i32) : void, cc "c"
entry:
    ret
.endproc

.proc export @fb_End (%errlevel: i32) : void, cc "c"
entry:
    ret
.endproc

.proc @__fb_rt_print_mask (%mask: i32) : void, cc "c"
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

.proc export @fb_PrintVoid (%fnum: i32, %mask: i32) : void, cc "c"
entry:
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintInt (%fnum: i32, %val: i32, %mask: i32) : void, cc "c"
entry:
    %neg = cmp_lt_s.i32 %val, 0
    %f_pos = addr @__fb_rt_fmt_i32
    %f_neg = addr @__fb_rt_fmt_i32_neg
    %fmt = select.ptr %neg, %f_neg, %f_pos
    call @printf(%fmt, %val: i32)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintUInt (%fnum: i32, %val: i32, %mask: i32) : void, cc "c"
entry:
    %fmt = addr @__fb_rt_fmt_u32
    call @printf(%fmt, %val: i32)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintLongint (%fnum: i32, %val: i64, %mask: i32) : void, cc "c"
entry:
    %neg = cmp_lt_s.i64 %val, 0
    %f_pos = addr @__fb_rt_fmt_i64
    %f_neg = addr @__fb_rt_fmt_i64_neg
    %fmt = select.ptr %neg, %f_neg, %f_pos
    call @printf(%fmt, %val: i64)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintULongint (%fnum: i32, %val: i64, %mask: i32) : void, cc "c"
entry:
    %fmt = addr @__fb_rt_fmt_u64
    call @printf(%fmt, %val: i64)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintByte (%fnum: i32, %val: i8 signext, %mask: i32) : void, cc "c"
entry:
    %v32 = sext.i32 %val
    call @fb_PrintInt(%fnum, %v32, %mask)
    ret
.endproc

.proc export @fb_PrintUByte (%fnum: i32, %val: i8 zeroext, %mask: i32) : void, cc "c"
entry:
    %v32 = zext.i32 %val
    call @fb_PrintUInt(%fnum, %v32, %mask)
    ret
.endproc

.proc export @fb_PrintShort (%fnum: i32, %val: i16 signext, %mask: i32) : void, cc "c"
entry:
    %v32 = sext.i32 %val
    call @fb_PrintInt(%fnum, %v32, %mask)
    ret
.endproc

.proc export @fb_PrintUShort (%fnum: i32, %val: i16 zeroext, %mask: i32) : void, cc "c"
entry:
    %v32 = zext.i32 %val
    call @fb_PrintUInt(%fnum, %v32, %mask)
    ret
.endproc

.proc export @fb_PrintBool (%fnum: i32, %val: i8 zeroext, %mask: i32) : void, cc "c"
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

.proc export @fb_PrintDouble (%fnum: i32, %val: f64, %mask: i32) : void, cc "c"
entry:
    %neg = fcmp_olt.f64 %val, f64:0x0000000000000000
    %f_pos = addr @__fb_rt_fmt_f64
    %f_neg = addr @__fb_rt_fmt_f64_neg
    %fmt = select.ptr %neg, %f_neg, %f_pos
    call @printf(%fmt, %val: f64)
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintSingle (%fnum: i32, %val: f32, %mask: i32) : void, cc "c"
entry:
    %d = fpext.f64 %val
    call @fb_PrintDouble(%fnum, %d, %mask)
    ret
.endproc

.proc export @fb_PrintString (%fnum: i32, %s: ptr, %mask: i32) : void, cc "c"
entry:
    %ok = cmp_ne.ptr %s, null
    br %ok, has_desc, done
has_desc:
    %p = load.ptr %s, align 8
    %pok = cmp_ne.ptr %p, null
    br %pok, do_print, done
do_print:
    %fmt = addr @__fb_rt_fmt_str
    call @printf(%fmt, %p: ptr)
    jmp done
done:
    call @__fb_rt_print_mask(%mask)
    ret
.endproc

.proc export @fb_PrintFixString (%fnum: i32, %s: ptr, %mask: i32) : void, cc "c"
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

.proc export @fb_StrAllocTempDescZEx (%s: ptr, %slen: i64) : ptr, cc "c"
entry:
    %desc = call @calloc(1, 24)
    store.ptr %s, %desc, align 8
    %p_len = ptr_add.i64 %desc, 8
    store.i64 %slen, %p_len, align 8
    %p_sz = ptr_add.i64 %desc, 16
    store.i64 %slen, %p_sz, align 8
    ret %desc
.endproc

.proc export @fb_StrAllocTempDescZ (%s: ptr) : ptr, cc "c"
entry:
    %slen = call @strlen(%s)
    %d = call @fb_StrAllocTempDescZEx(%s, %slen)
    ret %d
.endproc

.proc export @fb_StrDelete (%s: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @fb_StrInit (%dst: ptr, %dst_sz: i64, %src: ptr, %src_sz: i64, %fill: i32) : ptr, cc "c"
entry:
    %is_fb_src = cmp_eq.i64 %src_sz, -1
    br %is_fb_src, from_fb, from_z
from_fb:
    %sp = load.ptr %src, align 8
    %slen_p = ptr_add.i64 %src, 8
    %slen = load.i64 %slen_p, align 8
    jmp do_copy(%sp, %slen)
from_z:
    %zlen = call @strlen(%src)
    jmp do_copy(%src, %zlen)
do_copy (%cp: ptr, %clen: i64):
    %alloc = add.i64 %clen, 1
    %buf = call @malloc(%alloc)
    %has = cmp_ne.i64 %clen, 0
    br %has, cp_bytes, term_buf
cp_bytes:
    memcpy %buf, %cp, %clen, align 1
    jmp term_buf
term_buf:
    %endp = ptr_add.i64 %buf, %clen
    store.i8 0, %endp, align 1
    store.ptr %buf, %dst, align 8
    %dl = ptr_add.i64 %dst, 8
    store.i64 %clen, %dl, align 8
    %ds = ptr_add.i64 %dst, 16
    store.i64 %clen, %ds, align 8
    ret %dst
.endproc

.proc export @fb_StrAssign (%dst: ptr, %dst_sz: i64, %src: ptr, %src_sz: i64, %fill: i32) : ptr, cc "c"
entry:
    %r = call @fb_StrInit(%dst, %dst_sz, %src, %src_sz, %fill)
    ret %r
.endproc

.proc export @fb_StrLen (%s: ptr, %sz: i64) : i64, cc "c"
entry:
    %is_fb = cmp_eq.i64 %sz, -1
    br %is_fb, fb_len, z_len
fb_len:
    %lp = ptr_add.i64 %s, 8
    %l = load.i64 %lp, align 8
    ret %l
z_len:
    %zl = call @strlen(%s)
    ret %zl
.endproc

.proc export @fb_MemCopyClear (%dst: ptr, %dstlen: i64, %src: ptr, %srclen: i64) : void, cc "c"
entry:
    %c = cmp_lt_u.i64 %dstlen, %srclen
    %n = select.i64 %c, %dstlen, %srclen
    %has_n = cmp_ne.i64 %n, 0
    br %has_n, do_cp, check_pad
do_cp:
    memcpy %dst, %src, %n, align 1
    jmp check_pad
check_pad:
    %rem = sub.i64 %dstlen, %n
    %has_r = cmp_ne.i64 %rem, 0
    br %has_r, do_pad, done
do_pad:
    %p = ptr_add.i64 %dst, %n
    memset %p, 0, %rem, align 1
    jmp done
done:
    ret
.endproc
