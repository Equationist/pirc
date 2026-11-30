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

@__ada_raised_pfx  = data align 1 { "raised " }
@__ada_unknown_exc = data align 1 { "UNKNOWN_EXCEPTION", 0 }
@__ada_nl_byte     = data align 1 { "\n" }

// Thread-local runtime state slots (0..15) + per-thread allocator task group stack (256 * 2 i64)
@__ada_tls_slots = tls [16 x i64] = zeroinit, align 8
@__ada_tls_alloc = tls [512 x i64] = zeroinit, align 8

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
    switch.i32 %id, default .d0 [
        0 -> .e0,
        1 -> .e1,
        2 -> .e2,
        3 -> .e3,
        4 -> .e4,
        5 -> .e5,
        6 -> .e6,
        7 -> .e7,
        8 -> .e8,
        9 -> .e9,
        10 -> .e10,
        11 -> .e11,
        12 -> .e12,
        13 -> .e13
    ]
.e0:
    %p0 = addr @__ada_exc_constraint_error
    jmp .done(%p0)
.e1:
    %p1 = addr @__ada_exc_numeric_error
    jmp .done(%p1)
.e2:
    %p2 = addr @__ada_exc_program_error
    jmp .done(%p2)
.e3:
    %p3 = addr @__ada_exc_storage_error
    jmp .done(%p3)
.e4:
    %p4 = addr @__ada_exc_tasking_error
    jmp .done(%p4)
.e5:
    %p5 = addr @__ada_exc_status_error
    jmp .done(%p5)
.e6:
    %p6 = addr @__ada_exc_mode_error
    jmp .done(%p6)
.e7:
    %p7 = addr @__ada_exc_name_error
    jmp .done(%p7)
.e8:
    %p8 = addr @__ada_exc_use_error
    jmp .done(%p8)
.e9:
    %p9 = addr @__ada_exc_device_error
    jmp .done(%p9)
.e10:
    %p10 = addr @__ada_exc_end_error
    jmp .done(%p10)
.e11:
    %p11 = addr @__ada_exc_data_error
    jmp .done(%p11)
.e12:
    %p12 = addr @__ada_exc_layout_error
    jmp .done(%p12)
.e13:
    %p13 = addr @__ada_exc_time_error
    jmp .done(%p13)
.d0:
    %pd = addr @__ada_exc_program_error
    jmp .done(%pd)
.done(%p: ptr):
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

export func @ada_pir_fence() -> void cc "c" {
.entry:
    fence [seq_cst]
    ret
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

export func @ada_pir_load_f64(%addr: i64) -> f64 cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    %v = load.f64 %p, align 1
    ret %v
}

export func @ada_pir_store_f64(%addr: i64, %val: f64) -> void cc "c" {
.entry:
    %p = inttoptr.ptr %addr
    store.f64 %val, %p, align 1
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

export func @ada_pir_xor64(%a: i64, %b: i64) -> i64 cc "c" {
.entry:
    %r = xor.i64 %a, %b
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

export func @ada_pir_add_i128_range(%a: i64, %b: i64, %lo: i64, %hi: i64, %out_p: ptr, %out_ok: ptr) -> void cc "c" {
.entry:
    %a128 = sext.i128 %a
    %b128 = sext.i128 %b
    %sum  = add.i128 %a128, %b128
    %lo128 = sext.i128 %lo
    %hi128 = sext.i128 %hi
    %c1 = cmp_lt_s.i128 %sum, %lo128
    %c2 = cmp_gt_s.i128 %sum, %hi128
    %bad = or.i8 %c1, %c2
    br %bad, .oob, .ok
.ok:
    %res = trunc.i64 %sum
    store.i64 %res, %out_p, align 8
    store.i32 1, %out_ok, align 4
    ret
.oob:
    store.i64 0, %out_p, align 8
    store.i32 0, %out_ok, align 4
    ret
}

export func @ada_pir_sub_i128_range(%a: i64, %b: i64, %lo: i64, %hi: i64, %out_p: ptr, %out_ok: ptr) -> void cc "c" {
.entry:
    %a128 = sext.i128 %a
    %b128 = sext.i128 %b
    %dif  = sub.i128 %a128, %b128
    %lo128 = sext.i128 %lo
    %hi128 = sext.i128 %hi
    %c1 = cmp_lt_s.i128 %dif, %lo128
    %c2 = cmp_gt_s.i128 %dif, %hi128
    %bad = or.i8 %c1, %c2
    br %bad, .oob, .ok
.ok:
    %res = trunc.i64 %dif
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
