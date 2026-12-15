; Round 8 soundness & hardening regression tests:
; - Union global with ptr relocation when fields[0] is non-ptr
; - Pad-only wrapper aggregate globals & deep pad DAG memoization
; - Direct f32 literal parsing (no double-rounding on decimal midpoint)
; - ARM64 status-register-named symbol (@nzcv) quoting
; - memset with dynamic byte and constant len 0
; - Aggregate `memory` ABI attribute (SysV x86-64 MEMORY class for sz<=2)
; - 256-bit vector C-ABI param/return lowering
; - Self-tail-call elimination & inlining with ABI metadata clearing
; - LICM TLS address non-speculation & [readonly] call safety
.target "aarch64-apple-darwin"

.type @Pad1, layout, size 4, align 1
.endtype
.type @Pad2, struct
    .field @Pad1
    .field @Pad1
.endtype
.type @Pad3, struct
    .field @Pad2
    .field @Pad2
.endtype
.type @Pad4, struct
    .field @Pad3
    .field @Pad3
.endtype
.type @Pad5, struct
    .field @Pad4
    .field @Pad4
.endtype
.type @Pad6, struct
    .field @Pad5
    .field @Pad5
.endtype
.type @Pad7, struct
    .field @Pad6
    .field @Pad6
.endtype
.type @Pad8, struct
    .field @Pad7
    .field @Pad7
.endtype
.type @Pad9, struct
    .field @Pad8
    .field @Pad8
.endtype
.type @Pad10, struct
    .field @Pad9
    .field @Pad9
.endtype
.type @Pad11, struct
    .field @Pad10
    .field @Pad10
.endtype
.type @Pad12, struct
    .field @Pad11
    .field @Pad11
.endtype
.type @UnionReloc, union
    .field i64
    .field ptr
.endtype
.type @Mem2, array, 2, i8, align 2, memory

.data @target_val, i64, align 8
    .i64 123456789
.enddata
.data @u_reloc, @UnionReloc, align 8
    .ptr @target_val
.enddata
.data @pad_g, @Pad12, align 1
    .zero
.enddata
.tls @tls_g, i64, align 8
    .i64 77
.enddata
.data @nzcv, i64, align 8
    .i64 42
.enddata

.proc @ro_helper (%p: ptr) : i64, cc "c", readonly
entry:
    %v = load.i64 %p, align 8
    ret %v
.endproc

.proc @mem2_roundtrip (%out: retbuf(@Mem2), %in: byval(@Mem2)) : void, cc "c", nounwind
entry:
    %b0 = load.i8 %in, align 1
    %p1 = ptr_add.i64 %in, 1
    %b1 = load.i8 %p1, align 1
    %n0 = add.i8 %b0, 1
    %n1 = add.i8 %b1, 2
    store.i8 %n0, %out, align 1
    %o1 = ptr_add.i64 %out, 1
    store.i8 %n1, %o1, align 1
    ret
.endproc

.proc @vec256_add_sum (%a: v8i32, %b: v8i32) : i32, cc "c", nounwind
entry:
    %s = add.v8i32 %a, %b
    %e0 = extract.v8i32 %s, 0
    %e7 = extract.v8i32 %s, 7
    %sum = add.i32 %e0, %e7
    ret %sum
.endproc

.proc @tco_sum (%n: i64, %acc: i64) : i64, cc "c", nounwind
entry:
    %done = cmp_le_s.i64 %n, 0
    br %done, ret_acc, step
ret_acc:
    ret %acc
step:
    %n1 = sub.i64 %n, 1
    %acc1 = add.i64 %acc, %n
    %r = call @tco_sum(%n1, %acc1)
    ret %r
.endproc

.proc @licm_tls_and_ro (%n: i64, %buf: ptr) : i64, cc "c", nounwind
entry:
    jmp loop(0, 0)
loop (%i: i64, %acc: i64):
    %cond = cmp_lt_s.i64 %i, %n
    br %cond, body, exit
body:
    %tp = addr @tls_g
    %tv = load.i64 %tp, align 8
    store.i64 %i, %buf, align 8
    %rv = call @ro_helper(%buf)
    %t1 = add.i64 %acc, %tv
    %t2 = add.i64 %t1, %rv
    %ni = add.i64 %i, 1
    jmp loop(%ni, %t2)
exit:
    ret %acc
.endproc

.proc @f32_exact_parse () : i32, cc "c", nounwind
entry:
    %f = const.f32 7.03853069e-26
    %bits = bitcast.i32 %f
    %ok = cmp_eq.i32 %bits, 363110694
    %r = zext.i32 %ok
    ret %r
.endproc

.proc export @main () : i32, cc "c"
entry:
    %up = addr @u_reloc
    %ptr_val = load.ptr %up, align 8
    %tv = load.i64 %ptr_val, align 8
    %ok1 = cmp_eq.i64 %tv, 123456789
    %np = addr @nzcv
    %nv = load.i64 %np, align 8
    %ok2 = cmp_eq.i64 %nv, 42
    %slot = alloca i64, align 8
    store.i64 999, %slot, align 8
    %dyn_b = trunc.i8 %nv
    memset %slot, %dyn_b, 0, align 8
    %sv = load.i64 %slot, align 8
    %ok3 = cmp_eq.i64 %sv, 999
    %m_in = alloca @Mem2, align 2
    %m_out = alloca @Mem2, align 2
    store.i8 10, %m_in, align 1
    %mi1 = ptr_add.i64 %m_in, 1
    store.i8 20, %mi1, align 1
    call @mem2_roundtrip(%m_out, %m_in)
    %mo0 = load.i8 %m_out, align 1
    %mo1p = ptr_add.i64 %m_out, 1
    %mo1 = load.i8 %mo1p, align 1
    %ok4a = cmp_eq.i8 %mo0, 11
    %ok4b = cmp_eq.i8 %mo1, 22
    %ok4 = and.i8 %ok4a, %ok4b
    %va = splat.v8i32 3
    %vb = splat.v8i32 4
    %vsum = call @vec256_add_sum(%va, %vb)
    %ok5 = cmp_eq.i32 %vsum, 14
    %ts = call @tco_sum(10, 0)
    %ok6 = cmp_eq.i64 %ts, 55
    %ls = call @licm_tls_and_ro(4, %slot)
    %ok7 = cmp_eq.i64 %ls, 314
    %fok = call @f32_exact_parse()
    %ok8 = cmp_eq.i32 %fok, 1
    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %a1, %ok3
    %a3 = and.i8 %a2, %ok4
    %a4 = and.i8 %a3, %ok5
    %a5 = and.i8 %a4, %ok6
    %a6 = and.i8 %a5, %ok7
    %all = and.i8 %a6, %ok8
    %res = zext.i32 %all
    %retv = sub.i32 1, %res
    ret %retv
.endproc
