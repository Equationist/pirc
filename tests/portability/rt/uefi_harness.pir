; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Minimal UEFI harness for x86_64-unknown-uefi and aarch64-unknown-uefi.
; Calls @main(), emits "<<PIR_EXIT:NNN>>\n" to ConOut, and shuts down QEMU via ResetSystem.

.sig @EfiOutputString (ptr, ptr) : i64, cc "c"
.sig @EfiResetSystem (i32, i64, i64, ptr) : void, cc "c"

.proc extern @main () : i32, cc "c"

.rodata @uefi_pfx, align 1
    .bytes "<<PIR_EXIT:\0"
.enddata

.rodata @uefi_sfx, align 1
    .bytes ">>\n\0"
.enddata

.proc @uefi_emit_ascii (%con_out: ptr, %s: ptr) : void, cc "c", noinline, nounwind
entry:
    %u16 = alloca.ptr 128, align 2
    jmp loop(0, 0)
loop(%si: i64, %di: i64):
    %sp = ptr_add.i64 %s, %si
    %ch = load.i8 %sp, align 1
    %is_end = cmp_eq.i8 %ch, 0
    br %is_end, done, check_nl
check_nl:
    %is_nl = cmp_eq.i8 %ch, 10
    br %is_nl, emit_crlf, emit_ch
emit_crlf:
    %bo0 = shl.i64 %di, 1
    %dp0 = ptr_add.i64 %u16, %bo0
    store.i16 13, %dp0, align 2
    %di1 = add.i64 %di, 1
    %bo1 = shl.i64 %di1, 1
    %dp1 = ptr_add.i64 %u16, %bo1
    store.i16 10, %dp1, align 2
    %di2 = add.i64 %di1, 1
    %si_nl = add.i64 %si, 1
    jmp loop(%si_nl, %di2)
emit_ch:
    %wch = zext.i16 %ch
    %bo = shl.i64 %di, 1
    %dp = ptr_add.i64 %u16, %bo
    store.i16 %wch, %dp, align 2
    %di_n = add.i64 %di, 1
    %si_n = add.i64 %si, 1
    jmp loop(%si_n, %di_n)
done:
    %bo_end = shl.i64 %di, 1
    %dp_end = ptr_add.i64 %u16, %bo_end
    store.i16 0, %dp_end, align 2
    %fn_slot = ptr_add.i64 %con_out, 8
    %out_fn = load.ptr %fn_slot, align 8
    %_st = call_indirect @EfiOutputString, %out_fn(%con_out, %u16)
    ret
.endproc

.proc @uefi_emit_u8 (%con_out: ptr, %val: i32) : void, cc "c", noinline, nounwind
entry:
    %buf = alloca.ptr 8, align 1
    %v = and.i32 %val, 255
    %h = div_u.i32 %v, 100
    %r1 = rem_u.i32 %v, 100
    %t = div_u.i32 %r1, 10
    %u = rem_u.i32 %r1, 10
    %has_h = cmp_ne.i32 %h, 0
    br %has_h, emit_3, chk_2
emit_3:
    %ch0 = add.i32 %h, 48
    %b0 = trunc.i8 %ch0
    store.i8 %b0, %buf, align 1
    %ch1 = add.i32 %t, 48
    %b1 = trunc.i8 %ch1
    %p1 = ptr_add.i64 %buf, 1
    store.i8 %b1, %p1, align 1
    %ch2 = add.i32 %u, 48
    %b2 = trunc.i8 %ch2
    %p2 = ptr_add.i64 %buf, 2
    store.i8 %b2, %p2, align 1
    %p3 = ptr_add.i64 %buf, 3
    store.i8 0, %p3, align 1
    call @uefi_emit_ascii(%con_out, %buf)
    ret
chk_2:
    %has_t = cmp_ne.i32 %t, 0
    br %has_t, emit_2, emit_1
emit_2:
    %ch1b = add.i32 %t, 48
    %b1b = trunc.i8 %ch1b
    store.i8 %b1b, %buf, align 1
    %ch2b = add.i32 %u, 48
    %b2b = trunc.i8 %ch2b
    %p1b = ptr_add.i64 %buf, 1
    store.i8 %b2b, %p1b, align 1
    %p2b = ptr_add.i64 %buf, 2
    store.i8 0, %p2b, align 1
    call @uefi_emit_ascii(%con_out, %buf)
    ret
emit_1:
    %ch2c = add.i32 %u, 48
    %b2c = trunc.i8 %ch2c
    store.i8 %b2c, %buf, align 1
    %p1c = ptr_add.i64 %buf, 1
    store.i8 0, %p1c, align 1
    call @uefi_emit_ascii(%con_out, %buf)
    ret
.endproc

.proc export @__pir_setjmp (%buf: ptr) : i32, cc "c", nounwind
entry:
    ret 0
.endproc

.proc export @__pir_unwind_resume (%exc: ptr) : void, cc "c", noreturn
entry:
    trap
.endproc

.proc export @memcpy (%dst: ptr, %src: ptr, %n: i64) : ptr, cc "c", nounwind
entry:
    jmp cp_loop(0)
cp_loop(%i: i64):
    %done = cmp_ge_u.i64 %i, %n
    br %done, cp_end, cp_body
cp_body:
    %sp = ptr_add.i64 %src, %i
    %b = load.i8 %sp, align 1
    %dp = ptr_add.i64 %dst, %i
    store.i8 %b, %dp, align 1
    %in = add.i64 %i, 1
    jmp cp_loop(%in)
cp_end:
    ret %dst
.endproc

.proc export @memmove (%dst: ptr, %src: ptr, %n: i64) : ptr, cc "c", nounwind
entry:
    %d_i = ptrtoint.i64 %dst
    %s_i = ptrtoint.i64 %src
    %rev = cmp_gt_u.i64 %d_i, %s_i
    br %rev, mm_rev(%n), mm_fwd(0)
mm_fwd(%i: i64):
    %fd = cmp_ge_u.i64 %i, %n
    br %fd, mm_end, mm_fb
mm_fb:
    %sp = ptr_add.i64 %src, %i
    %b = load.i8 %sp, align 1
    %dp = ptr_add.i64 %dst, %i
    store.i8 %b, %dp, align 1
    %in = add.i64 %i, 1
    jmp mm_fwd(%in)
mm_rev(%j: i64):
    %rd = cmp_eq.i64 %j, 0
    br %rd, mm_end, mm_rb
mm_rb:
    %jm = sub.i64 %j, 1
    %sp2 = ptr_add.i64 %src, %jm
    %b2 = load.i8 %sp2, align 1
    %dp2 = ptr_add.i64 %dst, %jm
    store.i8 %b2, %dp2, align 1
    jmp mm_rev(%jm)
mm_end:
    ret %dst
.endproc

.proc export @memset (%dst: ptr, %c: i32, %n: i64) : ptr, cc "c", nounwind
entry:
    %b = trunc.i8 %c
    jmp ms_loop(0)
ms_loop(%i: i64):
    %done = cmp_ge_u.i64 %i, %n
    br %done, ms_end, ms_body
ms_body:
    %dp = ptr_add.i64 %dst, %i
    store.i8 %b, %dp, align 1
    %in = add.i64 %i, 1
    jmp ms_loop(%in)
ms_end:
    ret %dst
.endproc

.proc export @EfiMain (%img_handle: ptr, %sys_table: ptr) : i64, cc "c", nounwind
entry:
    %rc = call @main()
    %con_slot = ptr_add.i64 %sys_table, 64
    %con_out = load.ptr %con_slot, align 8
    %sp = addr @uefi_pfx
    call @uefi_emit_ascii(%con_out, %sp)
    call @uefi_emit_u8(%con_out, %rc)
    %ss = addr @uefi_sfx
    call @uefi_emit_ascii(%con_out, %ss)
    %rs_slot = ptr_add.i64 %sys_table, 88
    %rs = load.ptr %rs_slot, align 8
    %rst_slot = ptr_add.i64 %rs, 104
    %rst_fn = load.ptr %rst_slot, align 8
    %null_p = const.ptr 0
    call_indirect @EfiResetSystem, %rst_fn(2, 0, 0, %null_p)
    ret 0
.endproc
