// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause
//
// Platform-independent PIR primitive layer for the Ada 83 runtime.
// Provides ONLY primitives Ada 83 cannot express directly:
//   1. Predefined Ada exception identity tags (@__ada_exc_*)
//   2. @__ada_raise, @__ada_unhandled_exception, @__pir_rt_early_init
//   3. Ada_Pir_* (atomics, fences, TLS, raw memory, bitwise/unsigned/f64-bits, i128,
//      indirect task body dispatch)
//
// All @__pir_os_* PAL imports and @__ada_* C-ABI exports are bound directly in
// Ada via pragma Import (C) / pragma Export (C).

target "generic"

// =========================================================================
// External PIR Runtime & PAL Declarations (used directly by this module)
// =========================================================================

extern func @__pir_unwind_resume(%exn: ptr) -> void cc "c" noreturn
extern func @__pir_os_fd_write(%fd: i32, %buf: ptr, %len: i64) -> i64 cc "c"
extern func @__pir_os_exit(%code: i32) -> void cc "c" noreturn
extern func @__pir_os_abort() -> void cc "c" noreturn
extern func @__pir_os_set_stack_overflow_tag(%tag: ptr) -> void cc "c"
extern func @__pir_os_stack_guard_install() -> ptr cc "c"
extern func @__pir_os_calloc(%count: i64, %size: i64) -> ptr cc "c"
extern func @__pir_os_free(%p: ptr) -> void cc "c"

// =========================================================================
// Predefined Ada Exception Identity Tags
// =========================================================================

export @__ada_exc_constraint_error = data align 1 { "CONSTRAINT_ERROR", 0 }
export @__ada_exc_numeric_error    = data align 1 { "NUMERIC_ERROR", 0 }
export @__ada_exc_program_error    = data align 1 { "PROGRAM_ERROR", 0 }
export @__ada_exc_storage_error    = data align 1 { "STORAGE_ERROR", 0 }
export @__ada_exc_tasking_error    = data align 1 { "TASKING_ERROR", 0 }
export @__ada_exc_status_error     = data align 1 { "IO_EXCEPTIONS.STATUS_ERROR", 0 }
export @__ada_exc_mode_error       = data align 1 { "IO_EXCEPTIONS.MODE_ERROR", 0 }
export @__ada_exc_name_error       = data align 1 { "IO_EXCEPTIONS.NAME_ERROR", 0 }
export @__ada_exc_use_error        = data align 1 { "IO_EXCEPTIONS.USE_ERROR", 0 }
export @__ada_exc_device_error     = data align 1 { "IO_EXCEPTIONS.DEVICE_ERROR", 0 }
export @__ada_exc_end_error        = data align 1 { "IO_EXCEPTIONS.END_ERROR", 0 }
export @__ada_exc_data_error       = data align 1 { "IO_EXCEPTIONS.DATA_ERROR", 0 }
export @__ada_exc_layout_error     = data align 1 { "IO_EXCEPTIONS.LAYOUT_ERROR", 0 }
export @__ada_exc_time_error       = data align 1 { "CALENDAR.TIME_ERROR", 0 }

@__ada_exc_tbl = data align 8 {
    ptr @__ada_exc_constraint_error,
    ptr @__ada_exc_numeric_error,
    ptr @__ada_exc_program_error,
    ptr @__ada_exc_storage_error,
    ptr @__ada_exc_tasking_error,
    ptr @__ada_exc_status_error,
    ptr @__ada_exc_mode_error,
    ptr @__ada_exc_name_error,
    ptr @__ada_exc_use_error,
    ptr @__ada_exc_device_error,
    ptr @__ada_exc_end_error,
    ptr @__ada_exc_data_error,
    ptr @__ada_exc_layout_error,
    ptr @__ada_exc_time_error
}

@__ada_raised_pfx  = data align 1 { "raised " }
@__ada_unknown_exc = data align 1 { "UNKNOWN_EXCEPTION", 0 }
@__ada_nl_byte     = data align 1 { "\n" }

// Thread-local runtime state slots (0..7) + per-thread allocator task group stack (256 * 2 i64)
@__ada_tls_slots = tls [8 x i64] = zeroinit, align 8
@__ada_tls_alloc = tls [512 x i64] = zeroinit, align 8

// Saved argv/argc and exit status for Ada 83 CLI tools
export @__ada_argc = global i32 = 0, align 4
export @__ada_argv = global ptr = null, align 8
export @__ada_exit_status = global i32 = 0, align 4

sig @AdaTaskBodySig = (ptr, ptr) -> void cc "c"

// =========================================================================
// Exception Raise & Unhandled Exception + Early Init Hook
// =========================================================================

export func @__ada_raise(%tag: ptr) -> void cc "c" noreturn {
.entry:
    call @__pir_unwind_resume(%tag)
    call @__pir_os_abort()
    unreachable
}

export func @__ada_unhandled_exception(%tag: ptr) -> void cc "c" noreturn {
.entry:
    %isnull = cmp_eq.ptr %tag, 0
    %unk = addr @__ada_unknown_exc
    %nm = select.ptr %isnull, %unk, %tag
    %pfx = addr @__ada_raised_pfx
    %w1 = call @__pir_os_fd_write(2, %pfx, 7)
    jmp .len_loop(0)
.len_loop(%i: i64):
    %cp = ptr_add.i64 %nm, %i
    %ch = load.i8 %cp, align 1
    %done = cmp_eq.i8 %ch, 0
    br %done, .len_done(%i), .len_next(%i)
.len_next(%j: i64):
    %jn = add.i64 %j, 1
    jmp .len_loop(%jn)
.len_done(%n: i64):
    %w2 = call @__pir_os_fd_write(2, %nm, %n)
    %nl = addr @__ada_nl_byte
    %w3 = call @__pir_os_fd_write(2, %nl, 1)
    call @__pir_os_exit(1)
    unreachable
}

export func @__pir_rt_early_init() -> void cc "c" {
.entry:
    %st = addr @__ada_exc_storage_error
    call @__pir_os_set_stack_overflow_tag(%st)
    %tok = call @__pir_os_stack_guard_install()
    ret
}

export func @ada_pir_exc_tag(%id: i32) -> i64 cc "c" {
.entry:
    %lo = cmp_lt_s.i32 %id, 0
    %hi = cmp_gt_s.i32 %id, 13
    %bad = or.i8 %lo, %hi
    %safe = select.i32 %bad, 2, %id
    %tbl = addr @__ada_exc_tbl
    %idx = sext.i64 %safe
    %ep = elem_ptr ptr, %tbl, %idx
    %p = load.ptr %ep, align 8
    %r = ptrtoint.i64 %p
    ret %r
}

export func @ada_pir_raise_id(%id: i32) -> void cc "c" noreturn {
.entry:
    %a = call @ada_pir_exc_tag(%id)
    %p = inttoptr.ptr %a
    call @__ada_raise(%p)
    unreachable
}

export func @ada_pir_raise_tag(%tag: i64) -> void cc "c" noreturn {
.entry:
    %p = inttoptr.ptr %tag
    call @__ada_raise(%p)
    unreachable
}

// =========================================================================
// Atomics & Memory Fences
// =========================================================================

export func @ada_pir_atomic_load_i32(%addr: i64) -> i32 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %v = atomic_load.i32 %p [acquire]
    ret %v
}

export func @ada_pir_atomic_store_i32(%addr: i64, %val: i32) -> void cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    atomic_store.i32 %val, %p [release]
    ret
}

export func @ada_pir_atomic_cas_i32(%addr: i64, %exp: i32, %des: i32) -> i32 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %old, %ok = atomic_cmpxchg.i32 %p, %exp, %des [acq_rel, acquire]
    %r = zext.i32 %ok
    ret %r
}

export func @ada_pir_atomic_add_i32(%addr: i64, %delta: i32) -> i32 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %old = atomic_rmw.add.i32 %p, %delta [acq_rel]
    %nv = add.i32 %old, %delta
    ret %nv
}

export func @ada_pir_atomic_sub_i32(%addr: i64, %delta: i32) -> i32 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %old = atomic_rmw.sub.i32 %p, %delta [acq_rel]
    %nv = sub.i32 %old, %delta
    ret %nv
}

export func @ada_pir_atomic_load_i64(%addr: i64) -> i64 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %v = atomic_load.i64 %p [acquire]
    ret %v
}

export func @ada_pir_atomic_store_i64(%addr: i64, %val: i64) -> void cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    atomic_store.i64 %val, %p [release]
    ret
}

export func @ada_pir_atomic_cas_i64(%addr: i64, %exp: i64, %des: i64) -> i32 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %old, %ok = atomic_cmpxchg.i64 %p, %exp, %des [acq_rel, acquire]
    %r = zext.i32 %ok
    ret %r
}

export func @ada_pir_atomic_xchg_i64(%addr: i64, %val: i64) -> i64 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %old = atomic_rmw.xchg.i64 %p, %val [acq_rel]
    ret %old
}

export func @ada_pir_atomic_add_i64(%addr: i64, %delta: i64) -> i64 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %old = atomic_rmw.add.i64 %p, %delta [acq_rel]
    %nv = add.i64 %old, %delta
    ret %nv
}

export func @ada_pir_atomic_sub_i64(%addr: i64, %delta: i64) -> i64 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %old = atomic_rmw.sub.i64 %p, %delta [acq_rel]
    %nv = sub.i64 %old, %delta
    ret %nv
}

// =========================================================================
// Thread-Local Storage Accessors
// =========================================================================

export func @ada_pir_tls_get(%slot: i32) -> i64 cc "c" {
.entry:
    %base = addr @__ada_tls_slots
    %idx = sext.i64 %slot
    %ep = elem_ptr i64, %base, %idx
    %v = load.i64 %ep, align 8
    ret %v
}

export func @ada_pir_tls_set(%slot: i32, %val: i64) -> void cc "c" {
.entry:
    %base = addr @__ada_tls_slots
    %idx = sext.i64 %slot
    %ep = elem_ptr i64, %base, %idx
    store.i64 %val, %ep, align 8
    ret
}

export func @ada_pir_tls_alloc_buf() -> i64 cc "c" {
.entry:
    %base = addr @__ada_tls_alloc
    %r = ptrtoint.i64 %base
    ret %r
}

// =========================================================================
// Task-Inheritable Lexical Display for Separate Subunits (A83-08-01)
// Node layout: [4 x ptr] = { prev, key, val, is_heap } (32 bytes, align 8)
// Head pointer lives in @__ada_tls_slots[7] (TLS_SUBU_DISPLAY) and is
// inherited by child tasks at activation so parent activation memory and
// elaboration flags are shared across OS threads while concurrent callers
// and recursive activations stay isolated.
// =========================================================================

export func @__ada_display_get() -> ptr cc "c" {
.entry:
    %base = addr @__ada_tls_slots
    %ep = elem_ptr i64, %base, 7
    %v = load.i64 %ep, align 8
    %p = inttoptr.ptr %v
    ret %p
}

export func @__ada_display_push(%node: ptr, %key: ptr, %val: ptr) -> void cc "c" {
.entry:
    %base = addr @__ada_tls_slots
    %ep = elem_ptr i64, %base, 7
    %old_i = load.i64 %ep, align 8
    %old = inttoptr.ptr %old_i
    %f0 = elem_ptr ptr, %node, 0
    store.ptr %old, %f0, align 8
    %f1 = elem_ptr ptr, %node, 1
    store.ptr %key, %f1, align 8
    %f2 = elem_ptr ptr, %node, 2
    store.ptr %val, %f2, align 8
    %f3 = elem_ptr ptr, %node, 3
    store.ptr 0, %f3, align 8
    %ni = ptrtoint.i64 %node
    store.i64 %ni, %ep, align 8
    ret
}

export func @__ada_display_alloc_push(%key: ptr, %sz: i64) -> ptr cc "c" {
.entry:
    %tot = add.i64 %sz, 32
    %buf = call @__pir_os_calloc(1, %tot)
    %is_null = cmp_eq.ptr %buf, 0
    br %is_null, .oom, .ok
.oom:
    call @ada_pir_raise_id(3)
    unreachable
.ok:
    %val = ptr_add.i64 %buf, 32
    %base = addr @__ada_tls_slots
    %ep = elem_ptr i64, %base, 7
    %old_i = load.i64 %ep, align 8
    %old = inttoptr.ptr %old_i
    %f0 = elem_ptr ptr, %buf, 0
    store.ptr %old, %f0, align 8
    %f1 = elem_ptr ptr, %buf, 1
    store.ptr %key, %f1, align 8
    %f2 = elem_ptr ptr, %buf, 2
    store.ptr %val, %f2, align 8
    %f3 = elem_ptr ptr, %buf, 3
    %one = inttoptr.ptr 1
    store.ptr %one, %f3, align 8
    %bi = ptrtoint.i64 %buf
    store.i64 %bi, %ep, align 8
    ret %val
}

export func @__ada_display_lookup(%key: ptr) -> ptr cc "c" {
.entry:
    %base = addr @__ada_tls_slots
    %ep = elem_ptr i64, %base, 7
    %head_i = load.i64 %ep, align 8
    %head = inttoptr.ptr %head_i
    jmp .loop(%head)
.loop(%cur: ptr):
    %at_end = cmp_eq.ptr %cur, 0
    br %at_end, .miss, .chk(%cur)
.chk(%c: ptr):
    %fk = elem_ptr ptr, %c, 1
    %k = load.ptr %fk, align 8
    %hit = cmp_eq.ptr %k, %key
    br %hit, .found(%c), .next(%c)
.found(%f: ptr):
    %fv = elem_ptr ptr, %f, 2
    %v = load.ptr %fv, align 8
    ret %v
.next(%n: ptr):
    %fp = elem_ptr ptr, %n, 0
    %nxt = load.ptr %fp, align 8
    jmp .loop(%nxt)
.miss:
    ret %key
}

export func @__ada_display_pop_to(%saved: ptr) -> void cc "c" {
.entry:
    %base = addr @__ada_tls_slots
    %ep = elem_ptr i64, %base, 7
    %head_i = load.i64 %ep, align 8
    %head = inttoptr.ptr %head_i
    jmp .loop(%head)
.loop(%cur: ptr):
    %done1 = cmp_eq.ptr %cur, %saved
    %done2 = cmp_eq.ptr %cur, 0
    %done = or.i8 %done1, %done2
    br %done, .finish, .step(%cur)
.step(%c: ptr):
    %fp = elem_ptr ptr, %c, 0
    %nxt = load.ptr %fp, align 8
    %fh = elem_ptr ptr, %c, 3
    %hv = load.ptr %fh, align 8
    %is_heap = cmp_ne.ptr %hv, 0
    br %is_heap, .do_free(%c, %nxt), .loop(%nxt)
.do_free(%cf: ptr, %nx: ptr):
    call @__pir_os_free(%cf)
    jmp .loop(%nx)
.finish:
    %si = ptrtoint.i64 %saved
    store.i64 %si, %ep, align 8
    ret
}

// =========================================================================
// Raw Memory Operations
// =========================================================================

export func @ada_pir_load_u8(%addr: i64) -> i32 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %b = load.i8 %p, align 1
    %r = zext.i32 %b
    ret %r
}

export func @ada_pir_store_u8(%addr: i64, %val: i32) -> void cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %b = trunc.i8 %val
    store.i8 %b, %p, align 1
    ret
}

export func @ada_pir_load_i32(%addr: i64) -> i32 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %v = load.i32 %p, align 1
    ret %v
}

export func @ada_pir_store_i32(%addr: i64, %val: i32) -> void cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    store.i32 %val, %p, align 1
    ret
}

export func @ada_pir_load_i64(%addr: i64) -> i64 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %v = load.i64 %p, align 1
    ret %v
}

export func @ada_pir_store_i64(%addr: i64, %val: i64) -> void cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    store.i64 %val, %p, align 1
    ret
}

export func @ada_pir_memcpy(%dst: i64, %src: i64, %len: i64) -> void cc "c" {
.entry:
    %c = cmp_le_s.i64 %len, 0
    br %c, .done, .copy
.copy:
    %dp = inttoptr.ptr %dst
    %sp = inttoptr.ptr %src
    memmove %dp, %sp, %len, align 1
    jmp .done
.done:
    ret
}

export func @ada_pir_memset(%dst: i64, %byte_v: i32, %len: i64) -> void cc "c" {
.entry:
    %c = cmp_le_s.i64 %len, 0
    br %c, .done, .fill
.fill:
    %dp = inttoptr.ptr %dst
    %bv = trunc.i8 %byte_v
    memset %dp, %bv, %len, align 1
    jmp .done
.done:
    ret
}

// =========================================================================
// Bitwise, Unsigned 64-bit, CLZ, and IEEE-754 Bit Helpers
// =========================================================================

export func @ada_pir_and64(%a: i64, %b: i64) -> i64 cc "c" {
.entry:
    %r = and.i64 %a, %b
    ret %r
}

export func @ada_pir_or64(%a: i64, %b: i64) -> i64 cc "c" {
.entry:
    %r = or.i64 %a, %b
    ret %r
}

export func @ada_pir_shl64(%a: i64, %s: i32) -> i64 cc "c" {
.entry:
    %s64 = zext.i64 %s
    %r = shl.i64 %a, %s64
    ret %r
}

export func @ada_pir_shr64(%a: i64, %s: i32) -> i64 cc "c" {
.entry:
    %s64 = zext.i64 %s
    %r = shr.i64 %a, %s64
    ret %r
}

export func @ada_pir_clz64(%a: i64) -> i32 cc "c" {
.entry:
    %c = clz.i64 %a
    %r = trunc.i32 %c
    ret %r
}

export func @ada_pir_f64_to_bits(%x: f64) -> i64 cc "c" {
.entry:
    %r = bitcast.i64 %x
    ret %r
}

export func @ada_pir_bits_to_f64(%b: i64) -> f64 cc "c" {
.entry:
    %r = bitcast.f64 %b
    ret %r
}

export func @ada_pir_f32_to_bits(%x: f32) -> i32 cc "c" {
.entry:
    %r = bitcast.i32 %x
    ret %r
}

export func @ada_pir_u64_div(%a: i64, %b: i64) -> i64 cc "c" {
.entry:
    %r = div_u.i64 %a, %b
    ret %r
}

export func @ada_pir_u64_rem(%a: i64, %b: i64) -> i64 cc "c" {
.entry:
    %r = rem_u.i64 %a, %b
    ret %r
}

export func @ada_pir_u64_lt(%a: i64, %b: i64) -> i32 cc "c" {
.entry:
    %c = cmp_lt_u.i64 %a, %b
    %r = zext.i32 %c
    ret %r
}

export func @ada_pir_u64_le(%a: i64, %b: i64) -> i32 cc "c" {
.entry:
    %c = cmp_le_u.i64 %a, %b
    %r = zext.i32 %c
    ret %r
}

export func @ada_pir_u64_to_f64(%a: i64) -> f64 cc "c" {
.entry:
    %r = uitofp.f64 %a
    ret %r
}

export func @ada_pir_i64_mul_wrap(%a: i64, %b: i64) -> i64 cc "c" {
.entry:
    %r = mul.i64 %a, %b [wrap]
    ret %r
}

export func @ada_pir_i64_add_wrap(%a: i64, %b: i64) -> i64 cc "c" {
.entry:
    %r = add.i64 %a, %b [wrap]
    ret %r
}

export func @ada_pir_i64_sub_wrap(%a: i64, %b: i64) -> i64 cc "c" {
.entry:
    %r = sub.i64 %a, %b [wrap]
    ret %r
}

// =========================================================================
// Exact 128-bit Arithmetic (Native PIR i128 Lowering)
// =========================================================================

export func @ada_pir_mul_ovf_i64(%a: i64, %b: i64, %out_p: ptr, %out_ovf: ptr) -> void cc "c" {
.entry:
    %prod, %ovf = mul_ovf_s.i64 %a, %b
    store.i64 %prod, %out_p, align 8
    %r = zext.i32 %ovf
    store.i32 %r, %out_ovf, align 4
    ret
}

export func @ada_pir_addsub_i128_range(%a: i64, %b: i64, %is_sub: i32, %lo: i64, %hi: i64, %out_p: ptr, %out_ok: ptr) -> void cc "c" {
.entry:
    %a128 = sext.i128 %a
    %b128 = sext.i128 %b
    %sum  = add.i128 %a128, %b128
    %dif  = sub.i128 %a128, %b128
    %subb = cmp_ne.i32 %is_sub, 0
    %val  = select.i128 %subb, %dif, %sum
    %lo128 = sext.i128 %lo
    %hi128 = sext.i128 %hi
    %c1 = cmp_lt_s.i128 %val, %lo128
    %c2 = cmp_gt_s.i128 %val, %hi128
    %bad = or.i8 %c1, %c2
    br %bad, .oob, .ok
.ok:
    %res = trunc.i64 %val
    store.i64 %res, %out_p, align 8
    store.i32 1, %out_ok, align 4
    ret
.oob:
    store.i64 0, %out_p, align 8
    store.i32 0, %out_ok, align 4
    ret
}

export func @ada_pir_u128_mul(%a: i64, %b: i64, %out_lo: ptr, %out_hi: ptr) -> void cc "c" {
.entry:
    %lo, %hi = mul_wide_u.i64 %a, %b
    store.i64 %lo, %out_lo, align 8
    store.i64 %hi, %out_hi, align 8
    ret
}

export func @ada_pir_u128_add(%alo: i64, %ahi: i64, %blo: i64, %bhi: i64, %out_lo: ptr, %out_hi: ptr) -> void cc "c" {
.entry:
    %slo, %cy = add_carry.i64 %alo, %blo, 0
    %shi, %cy2 = add_carry.i64 %ahi, %bhi, %cy
    store.i64 %slo, %out_lo, align 8
    store.i64 %shi, %out_hi, align 8
    ret
}

export func @ada_pir_u128_divmod(%nlo: i64, %nhi: i64, %dlo: i64, %dhi: i64, %out_qlo: ptr, %out_qhi: ptr, %out_rlo: ptr, %out_rhi: ptr) -> void cc "c" {
.entry:
    %nlo128 = zext.i128 %nlo
    %nhi128 = zext.i128 %nhi
    %nhis   = shl.i128 %nhi128, 64
    %num    = or.i128 %nlo128, %nhis
    %dlo128 = zext.i128 %dlo
    %dhi128 = zext.i128 %dhi
    %dhis   = shl.i128 %dhi128, 64
    %den    = or.i128 %dlo128, %dhis
    %q      = div_u.i128 %num, %den
    %r      = rem_u.i128 %num, %den
    %qlo    = trunc.i64 %q
    %qs     = shr.i128 %q, 64
    %qhi    = trunc.i64 %qs
    %rlo    = trunc.i64 %r
    %rs     = shr.i128 %r, 64
    %rhi    = trunc.i64 %rs
    store.i64 %qlo, %out_qlo, align 8
    store.i64 %qhi, %out_qhi, align 8
    store.i64 %rlo, %out_rlo, align 8
    store.i64 %rhi, %out_rhi, align 8
    ret
}

export func @ada_pir_u128_ge(%alo: i64, %ahi: i64, %blo: i64, %bhi: i64) -> i32 cc "c" {
.entry:
    %gt_hi = cmp_gt_u.i64 %ahi, %bhi
    %eq_hi = cmp_eq.i64 %ahi, %bhi
    %ge_lo = cmp_ge_u.i64 %alo, %blo
    %eq_ge = and.i8 %eq_hi, %ge_lo
    %ok    = or.i8 %gt_hi, %eq_ge
    %r     = zext.i32 %ok
    ret %r
}

// =========================================================================
// Indirect Task Body Call
// =========================================================================

export func @ada_pir_call_task_body(%fn: i64, %env: i64, %self: i64) -> void cc "c" {
.entry:
    %fp = inttoptr.ptr %fn
    %ep = inttoptr.ptr %env
    %sp = inttoptr.ptr %self
    call_indirect @AdaTaskBodySig, %fp(%ep, %sp)
    ret
}

// =========================================================================
// Command-Line Arguments & Exit Status (for self-hosted Ada 83 tools)
// =========================================================================

export func @__ada_set_cmd_args(%argc: i32, %argv: ptr) -> void cc "c" {
.entry:
    %pa = addr @__ada_argc
    store.i32 %argc, %pa, align 4
    %pv = addr @__ada_argv
    store.ptr %argv, %pv, align 8
    ret
}

export func @__ada_cmd_arg_count() -> i32 cc "c" {
.entry:
    %pa = addr @__ada_argc
    %c = load.i32 %pa, align 4
    %has = cmp_gt_s.i32 %c, 1
    %sub = sub.i32 %c, 1
    %res = select.i32 %has, %sub, 0
    ret %res
}

export func @__ada_cmd_arg_len(%idx: i32) -> i32 cc "c" {
.entry:
    %pa = addr @__ada_argc
    %c = load.i32 %pa, align 4
    %neg = cmp_lt_s.i32 %idx, 0
    %oob = cmp_ge_s.i32 %idx, %c
    %bad = or.i8 %neg, %oob
    br %bad, .zero, .ok
.ok:
    %pv = addr @__ada_argv
    %av = load.ptr %pv, align 8
    %is_null = cmp_eq.ptr %av, 0
    br %is_null, .zero, .load_str
.load_str:
    %i64 = sext.i64 %idx
    %ep = elem_ptr ptr, %av, %i64
    %sp = load.ptr %ep, align 8
    %snull = cmp_eq.ptr %sp, 0
    br %snull, .zero, .loop(0)
.loop(%n: i64):
    %cp = ptr_add.i64 %sp, %n
    %ch = load.i8 %cp, align 1
    %end = cmp_eq.i8 %ch, 0
    br %end, .done(%n), .next(%n)
.next(%k: i64):
    %kn = add.i64 %k, 1
    jmp .loop(%kn)
.done(%len: i64):
    %r = trunc.i32 %len
    ret %r
.zero:
    ret 0
}

export func @__ada_cmd_arg_copy(%idx: i32, %buf: ptr, %max_len: i32) -> i32 cc "c" {
.entry:
    %pa = addr @__ada_argc
    %c = load.i32 %pa, align 4
    %neg = cmp_lt_s.i32 %idx, 0
    %oob = cmp_ge_s.i32 %idx, %c
    %bad = or.i8 %neg, %oob
    br %bad, .zero, .ok
.ok:
    %pv = addr @__ada_argv
    %av = load.ptr %pv, align 8
    %is_null = cmp_eq.ptr %av, 0
    br %is_null, .zero, .load_str
.load_str:
    %i64 = sext.i64 %idx
    %ep = elem_ptr ptr, %av, %i64
    %sp = load.ptr %ep, align 8
    %snull = cmp_eq.ptr %sp, 0
    br %snull, .zero, .copy_loop(0)
.copy_loop(%n: i64):
    %n32 = trunc.i32 %n
    %lim = cmp_ge_s.i32 %n32, %max_len
    br %lim, .done(%n), .check_ch(%n)
.check_ch(%j: i64):
    %cp = ptr_add.i64 %sp, %j
    %ch = load.i8 %cp, align 1
    %end = cmp_eq.i8 %ch, 0
    br %end, .done(%j), .store_ch(%j, %ch)
.store_ch(%m: i64, %b: i8):
    %dp = ptr_add.i64 %buf, %m
    store.i8 %b, %dp, align 1
    %mn = add.i64 %m, 1
    jmp .copy_loop(%mn)
.done(%len: i64):
    %r = trunc.i32 %len
    ret %r
.zero:
    ret 0
}

export func @__ada_cmd_set_exit_status(%code: i32) -> void cc "c" {
.entry:
    %pe = addr @__ada_exit_status
    store.i32 %code, %pe, align 4
    ret
}

export func @__ada_cmd_get_exit_status() -> i32 cc "c" {
.entry:
    %pe = addr @__ada_exit_status
    %v = load.i32 %pe, align 4
    ret %v
}
