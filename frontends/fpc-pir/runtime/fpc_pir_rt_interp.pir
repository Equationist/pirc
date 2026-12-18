; Lightweight pure-PIR runtime for executing FreePascal programs under `pirc --interp`.
; Uses only libc shims built into pirc's LIR interpreter (malloc/free/memcmp/
; printf/putchar/exit) and native PIR memory intrinsics (memcpy/memset).

.rodata @__firt_fmt_i64, align 1
    .bytes "%lld"
    .i8 0
.enddata
.rodata @__firt_fmt_u64, align 1
    .bytes "%llu"
    .i8 0
.enddata
.rodata @__firt_fmt_f64, align 1
    .bytes "%.15g"
    .i8 0
.enddata
.rodata @__firt_str_true, align 1
    .bytes "TRUE"
    .i8 0
.enddata
.rodata @__firt_str_false, align 1
    .bytes "FALSE"
    .i8 0
.enddata
.rodata @__firt_empty, align 1
    .i8 0
.enddata

.data export @fpc_pir_exitcode, align 4
    .zero 4
.enddata
.data export @fpc_pir_inoutres, align 2
    .zero 2
.enddata
.data @__firt_stdout_rec, align 8
    .zero 64
.enddata
.data @__firt_stdin_rec, align 8
    .zero 64
.enddata

.proc extern @malloc (%sz: i64) : ptr, cc "c"
.proc extern @free (%p: ptr) : void, cc "c"
.proc extern @memcmp (%a: ptr, %b: ptr, %n: i64) : i32, cc "c", signext
.proc extern @printf (%fmt: ptr, ...) : i32, cc "c", signext
.proc extern @putchar (%c: i32 signext) : i32, cc "c", signext
.proc extern @exit (%code: i32 signext) : void, cc "c", noreturn

.proc export @fpc_pir_set_args (%argc: i32 signext, %argv: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @fpc_pir_get_exitcode () : i32, cc "c", signext
entry:
    %a = addr @fpc_pir_exitcode
    %v = load.i32 %a, align 4
    ret %v
.endproc

.proc export @fpc_pir_set_exitcode (%v: i32 signext) : void, cc "c"
entry:
    %a = addr @fpc_pir_exitcode
    store.i32 %v, %a, align 4
    ret
.endproc

.proc export @fpc_pir_halt (%code: i32 signext) : void, cc "c", noreturn
entry:
    call @exit(%code)
    unreachable
.endproc

.proc export @fpc_pir_runerror (%code: i32 signext) : void, cc "c", noreturn
entry:
    call @exit(%code)
    unreachable
.endproc

.proc export @fpc_pir_getmem (%sz: i64) : ptr, cc "c"
entry:
    %ok = cmp_gt_s.i64 %sz, 0
    br %ok, L_alloc, L_one
L_one:
    %p1 = call @malloc(1)
    ret %p1
L_alloc:
    %p2 = call @malloc(%sz)
    ret %p2
.endproc

.proc export @fpc_pir_allocmem (%sz: i64) : ptr, cc "c"
entry:
    %p = call @fpc_pir_getmem(%sz)
    %ok = cmp_gt_s.i64 %sz, 0
    br %ok, L_z, L_done
L_z:
    memset %p, 0, %sz, align 1
    jmp L_done
L_done:
    ret %p
.endproc

.proc export @fpc_pir_freemem (%p: ptr) : void, cc "c"
entry:
    %ok = cmp_ne.ptr %p, null
    br %ok, L_f, L_d
L_f:
    call @free(%p)
    jmp L_d
L_d:
    ret
.endproc

.proc export @fpc_rt_zeromem (%p: ptr, %n: i64) : void, cc "c"
entry:
    %ok1 = cmp_ne.ptr %p, null
    br %ok1, L_c2, L_d
L_c2:
    %ok2 = cmp_gt_s.i64 %n, 0
    br %ok2, L_z, L_d
L_z:
    memset %p, 0, %n, align 1
    jmp L_d
L_d:
    ret
.endproc

.proc export @fpc_pir_fillchar (%p: ptr, %n: i64, %v: i8 zeroext) : void, cc "c"
entry:
    %ok = cmp_gt_s.i64 %n, 0
    br %ok, L_z, L_d
L_z:
    memset %p, %v, %n, align 1
    jmp L_d
L_d:
    ret
.endproc

.proc export @fpc_pir_move (%src: ptr, %dst: ptr, %n: i64) : void, cc "c"
entry:
    %ok = cmp_gt_s.i64 %n, 0
    br %ok, L_c, L_d
L_c:
    memcpy %dst, %src, %n, align 1
    jmp L_d
L_d:
    ret
.endproc

.proc export @fpc_rt_init_units () : void, cc "c"
entry:
    ret
.endproc

.proc export @fpc_rt_do_exit () : void, cc "c"
entry:
    ret
.endproc

.proc export @fpc_rt_iocheck () : void, cc "c"
entry:
    ret
.endproc

.proc export @fpc_rt_stackcheck (%sz: i64) : void, cc "c"
entry:
    ret
.endproc

; ---- Text Write Helpers ----

.proc export @fpc_rt_get_output () : ptr, cc "c"
entry:
    %p = addr @__firt_stdout_rec
    ret %p
.endproc

.proc export @fpc_rt_get_input () : ptr, cc "c"
entry:
    %p = addr @__firt_stdin_rec
    ret %p
.endproc

.proc export @fpc_rt_write_end (%f: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @fpc_rt_writeln_end (%f: ptr) : void, cc "c"
entry:
    %r = call @putchar(10)
    ret
.endproc

.proc export @fpc_rt_write_i64 (%len: i32 signext, %f: ptr, %v: i64) : void, cc "c"
entry:
    %fmt = addr @__firt_fmt_i64
    %r = call @printf(%fmt, %v)
    ret
.endproc

.proc export @fpc_rt_write_u64 (%len: i32 signext, %f: ptr, %v: i64) : void, cc "c"
entry:
    %fmt = addr @__firt_fmt_u64
    %r = call @printf(%fmt, %v)
    ret
.endproc

.proc export @fpc_rt_write_f64 (%rt: i32 signext, %fix: i32 signext, %len: i32 signext, %f: ptr, %v: f64) : void, cc "c"
entry:
    %fmt = addr @__firt_fmt_f64
    %r = call @printf(%fmt, %v)
    ret
.endproc

.proc export @fpc_rt_write_char (%len: i32 signext, %f: ptr, %c: i8 zeroext) : void, cc "c"
entry:
    %ci = zext.i32 %c
    %r = call @putchar(%ci)
    ret
.endproc

.proc export @fpc_rt_write_bool (%len: i32 signext, %f: ptr, %b: i8 zeroext) : void, cc "c"
entry:
    %nz = cmp_ne.i8 %b, 0
    br %nz, L_t, L_f
L_t:
    %st = addr @__firt_str_true
    %r1 = call @printf(%st)
    ret
L_f:
    %sf = addr @__firt_str_false
    %r2 = call @printf(%sf)
    ret
.endproc

.proc export @fpc_rt_write_sstr (%len: i32 signext, %f: ptr, %s: ptr) : void, cc "c"
entry:
    %ok = cmp_ne.ptr %s, null
    br %ok, L_go, L_done
L_go:
    %n8 = load.i8 %s, align 1
    %n = zext.i64 %n8
    %iv = alloca.ptr 8, align 8
    store.i64 1, %iv, align 8
    jmp L_lp
L_lp:
    %i = load.i64 %iv, align 8
    %cnd = cmp_le_s.i64 %i, %n
    br %cnd, L_bd, L_done
L_bd:
    %cp = ptr_add.i64 %s, %i
    %ch = load.i8 %cp, align 1
    %ci = zext.i32 %ch
    %pr = call @putchar(%ci)
    %ni = add.i64 %i, 1
    store.i64 %ni, %iv, align 8
    jmp L_lp
L_done:
    ret
.endproc

.proc export @fpc_rt_write_ansi (%len: i32 signext, %f: ptr, %s: ptr) : void, cc "c"
entry:
    %ok = cmp_ne.ptr %s, null
    br %ok, L_go, L_done
L_go:
    %n = call @fpc_pir_ansi_len(%s)
    %iv = alloca.ptr 8, align 8
    store.i64 0, %iv, align 8
    jmp L_lp
L_lp:
    %i = load.i64 %iv, align 8
    %cnd = cmp_lt_s.i64 %i, %n
    br %cnd, L_bd, L_done
L_bd:
    %cp = ptr_add.i64 %s, %i
    %ch = load.i8 %cp, align 1
    %ci = zext.i32 %ch
    %pr = call @putchar(%ci)
    %ni = add.i64 %i, 1
    store.i64 %ni, %iv, align 8
    jmp L_lp
L_done:
    ret
.endproc

.proc export @fpc_rt_write_pchar (%len: i32 signext, %f: ptr, %p: ptr) : void, cc "c"
entry:
    %ok = cmp_ne.ptr %p, null
    br %ok, L_go, L_done
L_go:
    %r = call @printf(%p)
    jmp L_done
L_done:
    ret
.endproc

.proc export @fpc_rt_write_enum (%ti: ptr, %o2s: ptr, %len: i64, %f: ptr, %ord: i32 signext) : void, cc "c"
entry:
    %v = sext.i64 %ord
    call @fpc_rt_write_i64(0, %f, %v)
    ret
.endproc

; ---- AnsiString & ShortString Helpers ----

.proc export @fpc_pir_ansi_len (%s: ptr) : i64, cc "c"
entry:
    %ok = cmp_ne.ptr %s, null
    br %ok, L_go, L_z
L_go:
    %lp = ptr_add.i64 %s, -8
    %l = load.i64 %lp, align 8
    ret %l
L_z:
    ret 0
.endproc

.proc export @fpc_pir_ansi_pchar (%s: ptr) : ptr, cc "c"
entry:
    %ok = cmp_ne.ptr %s, null
    br %ok, L_r, L_e
L_r:
    ret %s
L_e:
    %em = addr @__firt_empty
    ret %em
.endproc

.proc export @fpc_pir_ansi_new (%data: ptr, %len: i64) : ptr, cc "c"
entry:
    %ok = cmp_gt_s.i64 %len, 0
    br %ok, L_go, L_nil
L_nil:
    ret null
L_go:
    %sz1 = add.i64 %len, 25
    %raw = call @malloc(%sz1)
    store.i16 65001, %raw, align 2
    %ep = ptr_add.i64 %raw, 2
    store.i16 1, %ep, align 2
    %pp = ptr_add.i64 %raw, 4
    store.i32 0, %pp, align 4
    %rp = ptr_add.i64 %raw, 8
    store.i64 1, %rp, align 8
    %lp = ptr_add.i64 %raw, 16
    store.i64 %len, %lp, align 8
    %dp = ptr_add.i64 %raw, 24
    %hd = cmp_ne.ptr %data, null
    br %hd, L_cp, L_zf
L_cp:
    memcpy %dp, %data, %len, align 1
    jmp L_nul
L_zf:
    memset %dp, 0, %len, align 1
    jmp L_nul
L_nul:
    %np = ptr_add.i64 %dp, %len
    store.i8 0, %np, align 1
    ret %dp
.endproc

.proc export @fpc_pir_ansi_from_char (%c: i8 zeroext) : ptr, cc "c"
entry:
    %b = alloca.ptr 1, align 1
    store.i8 %c, %b, align 1
    %r = call @fpc_pir_ansi_new(%b, 1)
    ret %r
.endproc

.proc export @fpc_pir_ansi_concat (%a: ptr, %b: ptr) : ptr, cc "c"
entry:
    %la = call @fpc_pir_ansi_len(%a)
    %lb = call @fpc_pir_ansi_len(%b)
    %tot = add.i64 %la, %lb
    %ok = cmp_gt_s.i64 %tot, 0
    br %ok, L_go, L_nil
L_nil:
    ret null
L_go:
    %res = call @fpc_pir_ansi_new(null, %tot)
    %ha = cmp_gt_s.i64 %la, 0
    br %ha, L_ca, L_cb0
L_ca:
    memcpy %res, %a, %la, align 1
    jmp L_cb0
L_cb0:
    %hb = cmp_gt_s.i64 %lb, 0
    br %hb, L_cb, L_done
L_cb:
    %dst = ptr_add.i64 %res, %la
    memcpy %dst, %b, %lb, align 1
    jmp L_done
L_done:
    ret %res
.endproc

.proc export @fpc_pir_ansi_cmp (%a: ptr, %b: ptr) : i32, cc "c", signext
entry:
    %la = call @fpc_pir_ansi_len(%a)
    %lb = call @fpc_pir_ansi_len(%b)
    %lt = cmp_lt_s.i64 %la, %lb
    br %lt, L_ma, L_mb
L_ma:
    %m1 = alloca.ptr 8, align 8
    store.i64 %la, %m1, align 8
    jmp L_cmp
L_mb:
    %m2 = alloca.ptr 8, align 8
    store.i64 %lb, %m2, align 8
    jmp L_cmp2
L_cmp:
    %mn1 = load.i64 %m1, align 8
    %ok1 = cmp_gt_s.i64 %mn1, 0
    br %ok1, L_mc1, L_len
L_mc1:
    %c1 = call @memcmp(%a, %b, %mn1)
    %nz1 = cmp_ne.i32 %c1, 0
    br %nz1, L_ret1, L_len
L_ret1:
    ret %c1
L_cmp2:
    %mn2 = load.i64 %m2, align 8
    %ok2 = cmp_gt_s.i64 %mn2, 0
    br %ok2, L_mc2, L_len
L_mc2:
    %c2 = call @memcmp(%a, %b, %mn2)
    %nz2 = cmp_ne.i32 %c2, 0
    br %nz2, L_ret2, L_len
L_ret2:
    ret %c2
L_len:
    %d1 = cmp_lt_s.i64 %la, %lb
    br %d1, L_neg, L_chk
L_neg:
    ret -1
L_chk:
    %d2 = cmp_gt_s.i64 %la, %lb
    br %d2, L_pos, L_eq
L_pos:
    ret 1
L_eq:
    ret 0
.endproc

.proc export @fpc_pir_ansi_incref (%s: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @fpc_pir_ansi_decref (%s: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @fpc_pir_ansi_assign (%dst: ptr, %src: ptr) : void, cc "c"
entry:
    store.ptr %src, %dst, align 8
    ret
.endproc

.proc export @fpc_rt_ansi_decr (%ps: ptr) : void, cc "c"
entry:
    store.ptr null, %ps, align 8
    ret
.endproc

.proc export @fpc_rt_ansi_concat (%dst: ptr, %a: ptr, %b: ptr, %cp: i16 zeroext) : void, cc "c"
entry:
    %r = call @fpc_pir_ansi_concat(%a, %b)
    store.ptr %r, %dst, align 8
    ret
.endproc

.proc export @fpc_rt_ansi_cmp (%a: ptr, %b: ptr) : i64, cc "c"
entry:
    %c = call @fpc_pir_ansi_cmp(%a, %b)
    %r = sext.i64 %c
    ret %r
.endproc

.proc export @fpc_rt_ansi_setlength (%ps: ptr, %n: i64, %cp: i16 zeroext) : void, cc "c"
entry:
    %old = load.ptr %ps, align 8
    %ol = call @fpc_pir_ansi_len(%old)
    %ns = call @fpc_pir_ansi_new(null, %n)
    %c1 = cmp_gt_s.i64 %ol, 0
    br %c1, L_cp0, L_st
L_cp0:
    %c2 = cmp_gt_s.i64 %n, 0
    br %c2, L_cp1, L_st
L_cp1:
    %lt = cmp_lt_s.i64 %ol, %n
    br %lt, L_ca, L_cb
L_ca:
    memcpy %ns, %old, %ol, align 1
    jmp L_st
L_cb:
    memcpy %ns, %old, %n, align 1
    jmp L_st
L_st:
    store.ptr %ns, %ps, align 8
    ret
.endproc

.proc export @fpc_rt_sstr_to_ansi (%s: ptr, %cp: i16 zeroext) : ptr, cc "c"
entry:
    %ok = cmp_ne.ptr %s, null
    br %ok, L_g, L_n
L_n:
    ret null
L_g:
    %l8 = load.i8 %s, align 1
    %l = zext.i64 %l8
    %dp = ptr_add.i64 %s, 1
    %r = call @fpc_pir_ansi_new(%dp, %l)
    ret %r
.endproc

.proc export @fpc_pir_sstr_to_ansi (%s: ptr) : ptr, cc "c"
entry:
    %r = call @fpc_rt_sstr_to_ansi(%s, 65001)
    ret %r
.endproc

.proc export @fpc_pir_sstr_assign (%dst: ptr, %max: i64, %src: ptr) : void, cc "c"
entry:
    %ok = cmp_ne.ptr %src, null
    br %ok, L_g, L_z
L_z:
    store.i8 0, %dst, align 1
    ret
L_g:
    %c0 = cmp_lt_s.i64 %max, 0
    %m0 = select.i64 %c0, 0, %max
    %c1 = cmp_gt_s.i64 %m0, 255
    %mc = select.i64 %c1, 255, %m0
    %l8 = load.i8 %src, align 1
    %l = zext.i64 %l8
    %gt = cmp_gt_s.i64 %l, %mc
    %n = select.i64 %gt, %mc, %l
    %n8 = trunc.i8 %n
    store.i8 %n8, %dst, align 1
    %nz = cmp_gt_s.i64 %n, 0
    br %nz, L_cp, L_done
L_cp:
    %d2 = ptr_add.i64 %dst, 1
    %s2 = ptr_add.i64 %src, 1
    memcpy %d2, %s2, %n, align 1
    jmp L_done
L_done:
    ret
.endproc

.proc export @fpc_rt_sstr_assign (%len: i32 signext, %src: ptr, %dst: ptr) : void, cc "c"
entry:
    %l64 = sext.i64 %len
    call @fpc_pir_sstr_assign(%dst, %l64, %src)
    ret
.endproc

.proc export @fpc_rt_sstr_to_sstr (%dst: ptr, %max: i64, %src: ptr) : void, cc "c"
entry:
    call @fpc_pir_sstr_assign(%dst, %max, %src)
    ret
.endproc

.proc export @fpc_rt_sstr_concat (%dst: ptr, %max: i64, %a: ptr, %b: ptr) : void, cc "c"
entry:
    %c0 = cmp_lt_s.i64 %max, 0
    %m0 = select.i64 %c0, 0, %max
    %c1 = cmp_gt_s.i64 %m0, 255
    %mc = select.i64 %c1, 255, %m0
    %la8 = load.i8 %a, align 1
    %lb8 = load.i8 %b, align 1
    %la0 = zext.i64 %la8
    %lb0 = zext.i64 %lb8
    %ag = cmp_gt_s.i64 %la0, %mc
    %la = select.i64 %ag, %mc, %la0
    %rem = sub.i64 %mc, %la
    %bg = cmp_gt_s.i64 %lb0, %rem
    %lb = select.i64 %bg, %rem, %lb0
    %tot = add.i64 %la, %lb
    %tmp = alloca.ptr 256, align 1
    %t8 = trunc.i8 %tot
    store.i8 %t8, %tmp, align 1
    %ha = cmp_gt_s.i64 %la, 0
    br %ha, L_ca, L_cb0
L_ca:
    %d1 = ptr_add.i64 %tmp, 1
    %s1 = ptr_add.i64 %a, 1
    memcpy %d1, %s1, %la, align 1
    jmp L_cb0
L_cb0:
    %hb = cmp_gt_s.i64 %lb, 0
    br %hb, L_cb, L_fin
L_cb:
    %o2 = add.i64 %la, 1
    %d2 = ptr_add.i64 %tmp, %o2
    %s2 = ptr_add.i64 %b, 1
    memcpy %d2, %s2, %lb, align 1
    jmp L_fin
L_fin:
    %cp = add.i64 %tot, 1
    memcpy %dst, %tmp, %cp, align 1
    ret
.endproc

.proc export @fpc_pir_sstr_cmp (%a: ptr, %b: ptr) : i32, cc "c", signext
entry:
    %aa = call @fpc_pir_sstr_to_ansi(%a)
    %ba = call @fpc_pir_sstr_to_ansi(%b)
    %r = call @fpc_pir_ansi_cmp(%aa, %ba)
    ret %r
.endproc

.proc export @fpc_rt_char_to_ansi (%c: i8 zeroext, %cp: i16 zeroext) : ptr, cc "c"
entry:
    %r = call @fpc_pir_ansi_from_char(%c)
    ret %r
.endproc

; ---- Dynamic Arrays ----

.proc export @fpc_pir_dynarr_len (%a: ptr) : i64, cc "c"
entry:
    %ok = cmp_ne.ptr %a, null
    br %ok, L_g, L_z
L_z:
    ret 0
L_g:
    %hp = ptr_add.i64 %a, -8
    %h = load.i64 %hp, align 8
    %l = add.i64 %h, 1
    ret %l
.endproc

.proc export @fpc_pir_dynarr_high (%a: ptr) : i64, cc "c"
entry:
    %ok = cmp_ne.ptr %a, null
    br %ok, L_g, L_z
L_z:
    ret -1
L_g:
    %hp = ptr_add.i64 %a, -8
    %h = load.i64 %hp, align 8
    ret %h
.endproc

.proc export @fpc_rt_dynarr_clear (%p: ptr, %ti: ptr) : void, cc "c"
entry:
    store.ptr null, %p, align 8
    ret
.endproc

.proc export @fpc_rt_dynarr_decr (%p: ptr, %ti: ptr) : void, cc "c"
entry:
    store.ptr null, %p, align 8
    ret
.endproc

.proc export @fpc_rt_dynarr_incr (%p: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @fpc_rt_dynarr_assign (%dst: ptr, %src: ptr, %ti: ptr) : void, cc "c"
entry:
    store.ptr %src, %dst, align 8
    ret
.endproc

.proc export @fpc_rt_dynarr_setlength (%pa: ptr, %pti: ptr, %dc: i64, %dims: ptr) : void, cc "c"
entry:
    %n = load.i64 %dims, align 8
    %ok = cmp_gt_s.i64 %n, 0
    br %ok, L_esz, L_nil
L_nil:
    store.ptr null, %pa, align 8
    ret
L_esz:
    %esz_slot = alloca.ptr 8, align 8
    store.i64 8, %esz_slot, align 8
    %has_ti = cmp_ne.ptr %pti, null
    br %has_ti, L_rdti, L_al
L_rdti:
    %np = ptr_add.i64 %pti, 1
    %nlen8 = load.i8 %np, align 1
    %nlen = zext.i64 %nlen8
    %o1 = add.i64 %nlen, 9
    %ofs = and.i64 %o1, -8
    %ep = ptr_add.i64 %pti, %ofs
    %v = load.i64 %ep, align 8
    %vok1 = cmp_gt_s.i64 %v, 0
    %vok2 = cmp_lt_s.i64 %v, 1048576
    %vok = and.i8 %vok1, %vok2
    %eszc = select.i64 %vok, %v, 8
    store.i64 %eszc, %esz_slot, align 8
    jmp L_al
L_al:
    %esz = load.i64 %esz_slot, align 8
    %bytes = mul.i64 %n, %esz
    %tot = add.i64 %bytes, 16
    %raw = call @malloc(%tot)
    memset %raw, 0, %tot, align 1
    store.i64 1, %raw, align 8
    %hi = sub.i64 %n, 1
    %hp = ptr_add.i64 %raw, 8
    store.i64 %hi, %hp, align 8
    %dp = ptr_add.i64 %raw, 16
    %old = load.ptr %pa, align 8
    %ho = cmp_ne.ptr %old, null
    br %ho, L_cp, L_st
L_cp:
    %ol = call @fpc_pir_dynarr_len(%old)
    %lt = cmp_lt_s.i64 %ol, %n
    br %lt, L_c1, L_c2
L_c1:
    %b1 = mul.i64 %ol, %esz
    %nz1 = cmp_gt_s.i64 %b1, 0
    br %nz1, L_m1, L_st
L_m1:
    memcpy %dp, %old, %b1, align 1
    jmp L_st
L_c2:
    memcpy %dp, %old, %bytes, align 1
    jmp L_st
L_st:
    store.ptr %dp, %pa, align 8
    ret
.endproc

; ---- Objects / VMT / RTTI ----

.proc export @fpc_pir_obj_alloc (%vmt: ptr) : ptr, cc "c"
entry:
    %sz = load.i64 %vmt, align 8
    %ok = cmp_ge_s.i64 %sz, 8
    br %ok, L_al, L_min
L_min:
    %o1 = call @fpc_pir_allocmem(8)
    store.ptr %vmt, %o1, align 8
    ret %o1
L_al:
    %o2 = call @fpc_pir_allocmem(%sz)
    store.ptr %vmt, %o2, align 8
    ret %o2
.endproc

.alias export @fpc_pir_obj_alloc_fpc, @fpc_pir_obj_alloc

.proc export @fpc_pir_obj_free (%o: ptr) : void, cc "c"
entry:
    call @fpc_pir_freemem(%o)
    ret
.endproc

.proc export @fpc_pir_inherits_from (%vmt: ptr, %target: ptr) : i32, cc "c", signext
entry:
    %cv = alloca.ptr 8, align 8
    store.ptr %vmt, %cv, align 8
    jmp L_lp
L_lp:
    %c = load.ptr %cv, align 8
    %nz = cmp_ne.ptr %c, null
    br %nz, L_chk, L_no
L_chk:
    %eq = cmp_eq.ptr %c, %target
    br %eq, L_yes, L_nx
L_yes:
    ret 1
L_nx:
    %pp = ptr_add.i64 %c, 16
    %par = load.ptr %pp, align 8
    store.ptr %par, %cv, align 8
    jmp L_lp
L_no:
    ret 0
.endproc

.proc export @fpc_rt_is (%aclass: ptr, %aobj: ptr) : i8, cc "c", zeroext
entry:
    %nz = cmp_ne.ptr %aobj, null
    br %nz, L_go, L_no
L_go:
    %vmt = load.ptr %aobj, align 8
    %r = call @fpc_pir_inherits_from(%vmt, %aclass)
    %b = cmp_ne.i32 %r, 0
    ret %b
L_no:
    ret 0
.endproc

.proc export @fpc_rt_as (%aclass: ptr, %aobj: ptr) : ptr, cc "c"
entry:
    ret %aobj
.endproc

.proc export @fpc_rt_init_rtti (%d: ptr, %t: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @fpc_rt_fini_rtti (%d: ptr, %t: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @fpc_rt_sqr_f64 (%d: f64) : f64, cc "c"
entry:
    %r = fmul.f64 %d, %d
    ret %r
.endproc

.proc export @fpc_rt_sar64 (%v: i64, %sh: i8 zeroext) : i64, cc "c"
entry:
    %s = zext.i64 %sh
    %r = sar.i64 %v, %s
    ret %r
.endproc

; ---- Jumbo Set Helpers ----

.proc export @_SetIn (%s: ptr, %o: i32 signext, %n: i32 signext) : i32, cc "c", signext
entry:
    %o64 = sext.i64 %o
    %by = shr.i64 %o64, 3
    %bi = and.i64 %o64, 7
    %p = ptr_add.i64 %s, %by
    %b8 = load.i8 %p, align 1
    %b64 = zext.i64 %b8
    %sh = shr.i64 %b64, %bi
    %bit = and.i64 %sh, 1
    %r = trunc.i32 %bit
    ret %r
.endproc

.proc export @_SetInclude (%s: ptr, %o: i32 signext, %n: i32 signext) : void, cc "c"
entry:
    %o64 = sext.i64 %o
    %by = shr.i64 %o64, 3
    %bi = and.i64 %o64, 7
    %p = ptr_add.i64 %s, %by
    %b8 = load.i8 %p, align 1
    %b64 = zext.i64 %b8
    %m = shl.i64 1, %bi
    %nb = or.i64 %b64, %m
    %nb8 = trunc.i8 %nb
    store.i8 %nb8, %p, align 1
    ret
.endproc

.proc export @_SetExclude (%s: ptr, %o: i32 signext, %n: i32 signext) : void, cc "c"
entry:
    %o64 = sext.i64 %o
    %by = shr.i64 %o64, 3
    %bi = and.i64 %o64, 7
    %p = ptr_add.i64 %s, %by
    %b8 = load.i8 %p, align 1
    %b64 = zext.i64 %b8
    %m = shl.i64 1, %bi
    %nm = not.i64 %m
    %nb = and.i64 %b64, %nm
    %nb8 = trunc.i8 %nb
    store.i8 %nb8, %p, align 1
    ret
.endproc

; ---- Bitwise RTL Helpers (for --interp) ----

.proc export @SYSTEM____SARLONGINT_LONGINT_BYTE__LONGINT (%v: i32 signext, %sh: i8 zeroext) : i32, cc "c", signext
entry:
    %s32 = zext.i32 %sh
    %r = sar.i32 %v, %s32
    ret %r
.endproc

.proc export @SYSTEM____ROLDWORD_LONGWORD_BYTE__LONGWORD (%v: i32 zeroext, %sh: i8 zeroext) : i32, cc "c", zeroext
entry:
    %s32 = zext.i32 %sh
    %m = and.i32 %s32, 31
    %c = sub.i32 32, %m
    %a = shl.i32 %v, %m
    %b = shr.i32 %v, %c
    %r = or.i32 %a, %b
    ret %r
.endproc

.proc export @SYSTEM____RORDWORD_LONGWORD_BYTE__LONGWORD (%v: i32 zeroext, %sh: i8 zeroext) : i32, cc "c", zeroext
entry:
    %s32 = zext.i32 %sh
    %m = and.i32 %s32, 31
    %c = sub.i32 32, %m
    %a = shr.i32 %v, %m
    %b = shl.i32 %v, %c
    %r = or.i32 %a, %b
    ret %r
.endproc

.proc export @SYSTEM____BSFDWORD_LONGWORD__BYTE (%v: i32 zeroext) : i8, cc "c", zeroext
entry:
    %nz = cmp_eq.i32 %v, 0
    br %nz, L_z, L_go
L_z:
    ret 255
L_go:
    %c = ctz.i32 %v
    %r = trunc.i8 %c
    ret %r
.endproc

.proc export @SYSTEM____BSRDWORD_LONGWORD__BYTE (%v: i32 zeroext) : i8, cc "c", zeroext
entry:
    %nz = cmp_eq.i32 %v, 0
    br %nz, L_z, L_go
L_z:
    ret 255
L_go:
    %c = clz.i32 %v
    %b = sub.i32 31, %c
    %r = trunc.i8 %b
    ret %r
.endproc

.proc export @SYSTEM____POPCNT_LONGWORD__BYTE (%v: i32 zeroext) : i8, cc "c", zeroext
entry:
    %c = popcnt.i32 %v
    %r = trunc.i8 %c
    ret %r
.endproc

.proc export @SYSTEM____SWAPENDIAN_WORD__WORD (%v: i16 zeroext) : i16, cc "c", zeroext
entry:
    %r = bswap.i16 %v
    ret %r
.endproc

; ---- TObject VMT & Base Methods (for --interp OOP) ----

.proc export @SYSTEM___TOBJECT_______NEWINSTANCE__TOBJECT (%vmt: ptr) : ptr, cc "c"
entry:
    %o = call @fpc_pir_obj_alloc_fpc(%vmt)
    ret %o
.endproc

.proc export @SYSTEM___TOBJECT_______FREEINSTANCE (%self: ptr) : void, cc "c"
entry:
    call @fpc_pir_obj_free(%self)
    ret
.endproc

.proc export @SYSTEM___TOBJECT_______DESTROY (%self: ptr, %vmt: ptr) : void, cc "c"
entry:
    %nz = cmp_ne.ptr %vmt, null
    br %nz, L_free, L_done
L_free:
    call @fpc_pir_obj_free(%self)
    jmp L_done
L_done:
    ret
.endproc

.proc export @SYSTEM___TOBJECT_______AFTERCONSTRUCTION (%self: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @SYSTEM___TOBJECT_______BEFOREDESTRUCTION (%self: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @SYSTEM___TOBJECT_______SAFECALLEXCEPTION_TOBJECT_POINTER__LONGINT (%self: ptr, %eo: ptr, %ea: ptr) : i32, cc "c", signext
entry:
    ret 0
.endproc

.proc export @SYSTEM___TOBJECT_______DEFAULTHANDLER_formal (%self: ptr, %msg: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @SYSTEM___TOBJECT_______DEFAULTHANDLERSTR_formal (%self: ptr, %msg: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @SYSTEM___TOBJECT_______DISPATCH_formal (%self: ptr, %msg: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @SYSTEM___TOBJECT_______DISPATCHSTR_formal (%self: ptr, %msg: ptr) : void, cc "c"
entry:
    ret
.endproc

.proc export @SYSTEM___TOBJECT_______EQUALS_TOBJECT__BOOLEAN (%self: ptr, %other: ptr) : i8, cc "c", zeroext
entry:
    %eq = cmp_eq.ptr %self, %other
    ret %eq
.endproc

.proc export @SYSTEM___TOBJECT_______GETHASHCODE__INT64 (%self: ptr) : i64, cc "c"
entry:
    %h = ptrtoint.i64 %self
    ret %h
.endproc

.proc export @SYSTEM___TOBJECT_______TOSTRING__ANSISTRING (%self: ptr) : ptr, cc "c"
entry:
    ret null
.endproc

.rodata @__firt_tobj_name, align 1
    .i8 7
    .bytes "TObject"
.enddata

.data export @VMT__SYSTEM____TOBJECT, align 8
    .i64 8
    .i64 -8
    .i64 0
    .ptr @__firt_tobj_name
    .i64 0
    .i64 0
    .i64 0
    .i64 0
    .i64 0
    .i64 0
    .i64 0
    .i64 0
    .ptr @SYSTEM___TOBJECT_______DESTROY
    .ptr @SYSTEM___TOBJECT_______NEWINSTANCE__TOBJECT
    .ptr @SYSTEM___TOBJECT_______FREEINSTANCE
    .ptr @SYSTEM___TOBJECT_______SAFECALLEXCEPTION_TOBJECT_POINTER__LONGINT
    .ptr @SYSTEM___TOBJECT_______DEFAULTHANDLER_formal
    .ptr @SYSTEM___TOBJECT_______AFTERCONSTRUCTION
    .ptr @SYSTEM___TOBJECT_______BEFOREDESTRUCTION
    .ptr @SYSTEM___TOBJECT_______DEFAULTHANDLERSTR_formal
    .ptr @SYSTEM___TOBJECT_______DISPATCH_formal
    .ptr @SYSTEM___TOBJECT_______DISPATCHSTR_formal
    .ptr @SYSTEM___TOBJECT_______EQUALS_TOBJECT__BOOLEAN
    .ptr @SYSTEM___TOBJECT_______GETHASHCODE__INT64
    .ptr @SYSTEM___TOBJECT_______TOSTRING__ANSISTRING
    .i64 0
.enddata

.data export @VMT__SYSTEM____TOBJECT_indirect, align 8
    .ptr @VMT__SYSTEM____TOBJECT
.enddata

.data export @RTTI__SYSTEM____TOBJECT_indirect, align 8
    .i64 0
.enddata

.data export @RTTI__SYSTEM____BYTE_indirect, align 8
    .i64 0
.enddata

.data export @RTTI__SYSTEM____LONGINT_indirect, align 8
    .i64 0
.enddata
