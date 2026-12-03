// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause
//
// Platform-independent PIR primitive layer for the Ada 95 runtime.
// Provides:
//   1. Predefined Ada 95 exception identity tags (@__ada_exc_*)
//   2. Ada.Exceptions occurrence TLS buffer, @__ada_raise_occ, @__ada_raise,
//      @__ada_unhandled_exception, @__pir_rt_early_init
//   3. Ada.Tags membership & descriptor helpers
//   4. Ada.Finalization & Protected object indirect dispatch primitives
//   5. Atomics, TLS, raw memory, bitwise/i128 helpers, and libm math wrappers

target "generic"

// =========================================================================
// External PIR Runtime, PAL, and libm Declarations
// =========================================================================

extern func @__pir_unwind_resume(%exn: ptr) -> void cc "c" noreturn
extern func @__pir_os_alloc(%size: i64) -> ptr cc "c"
extern func @__pir_os_free(%p: ptr) -> void cc "c"
extern func @__pir_os_fd_write(%fd: i32, %buf: ptr, %len: i64) -> i64 cc "c"
extern func @__pir_os_exit(%code: i32) -> void cc "c" noreturn
extern func @__pir_os_abort() -> void cc "c" noreturn
extern func @__pir_os_set_stack_overflow_tag(%tag: ptr) -> void cc "c"
extern func @__pir_os_stack_guard_install() -> ptr cc "c"
extern func @__pir_os_mutex_new(%rec: i32) -> ptr cc "c"
extern func @__pir_os_mutex_free(%m: ptr) -> void cc "c"

// libm elementary functions (linked via -lm)
extern func @sin(%x: f64) -> f64 cc "c"
extern func @cos(%x: f64) -> f64 cc "c"
extern func @tan(%x: f64) -> f64 cc "c"
extern func @asin(%x: f64) -> f64 cc "c"
extern func @acos(%x: f64) -> f64 cc "c"
extern func @atan(%x: f64) -> f64 cc "c"
extern func @atan2(%y: f64, %x: f64) -> f64 cc "c"
extern func @sinh(%x: f64) -> f64 cc "c"
extern func @cosh(%x: f64) -> f64 cc "c"
extern func @tanh(%x: f64) -> f64 cc "c"
extern func @exp(%x: f64) -> f64 cc "c"
extern func @log(%x: f64) -> f64 cc "c"
extern func @sqrt(%x: f64) -> f64 cc "c"
extern func @pow(%x: f64, %y: f64) -> f64 cc "c"
extern func @floor(%x: f64) -> f64 cc "c"
extern func @ceil(%x: f64) -> f64 cc "c"
extern func @trunc(%x: f64) -> f64 cc "c"
extern func @round(%x: f64) -> f64 cc "c"
extern func @rint(%x: f64) -> f64 cc "c"
extern func @remainder(%x: f64, %y: f64) -> f64 cc "c"
extern func @nextafter(%x: f64, %y: f64) -> f64 cc "c"
extern func @copysign(%x: f64, %y: f64) -> f64 cc "c"
extern func @frexp(%x: f64, %exp: ptr) -> f64 cc "c"
extern func @ldexp(%x: f64, %n: i32) -> f64 cc "c"
extern func @asinh(%x: f64) -> f64 cc "c"
extern func @acosh(%x: f64) -> f64 cc "c"
extern func @atanh(%x: f64) -> f64 cc "c"

// =========================================================================
// Struct Types & Indirect Call Signatures
// =========================================================================

// Exception_Occurrence: { id: ptr (off 0), msg_len: i32 (off 8), pad: i32, msg: [256 x i8] (off 16) } = 272 bytes
type @AdaExcOcc = { ptr, i32, i32, [256 x i8] }

// Type_Tag_Rec (4 ptrs + 2 i32s precede i64 type_size so i64 is 8-byte aligned
// with zero struct padding on both 32-bit (24B) and 64-bit (40B) targets):
//   0: external_tag  (ptr -> C string)
//   1: expanded_name (ptr -> C string)
//   2: parent_tag    (ptr -> Type_Tag_Rec or null)
//   3: ancestors     (ptr -> [depth+1 x ptr])
//   4: depth         (i32)
//   5: num_prims     (i32)
//   6: type_size     (i64)
//   7: vtable        (ptr -> [num_prims x ptr])
//   8: stream_write  (ptr)
//   9: stream_read   (ptr)
//  10: stream_output (ptr)
//  11: stream_input  (ptr)
//  12: deep_adjust   (ptr)
//  13: deep_finalize (ptr)
type @AdaTagRec = { ptr, ptr, ptr, ptr, i32, i32, i64, ptr, ptr, ptr, ptr, ptr, ptr, ptr }

sig @AdaTaskBodySig       = (ptr, ptr) -> void cc "c"
sig @AdaFinalizerSig      = (ptr) -> void cc "c"
sig @AdaProtBarrierIdxSig = (ptr, i32) -> i8 cc "c"
sig @AdaProtEntryIdxSig   = (ptr, ptr, i32, ptr) -> i32 cc "c"

// =========================================================================
// Predefined Ada 95 Exception Identity Tags
// =========================================================================

export @__ada_exc_constraint_error = data align 1 { "CONSTRAINT_ERROR", 0 }
export @__ada_atc_active           = global i32 = 0, align 4
export @__ada_exc_numeric_error    = data align 1 { "CONSTRAINT_ERROR", 0 }
export @__ada_exc_program_error    = data align 1 { "PROGRAM_ERROR", 0 }
export @__ada_exc_storage_error    = data align 1 { "STORAGE_ERROR", 0 }
export @__ada_exc_tasking_error    = data align 1 { "TASKING_ERROR", 0 }
export @__ada_exc_status_error     = data align 1 { "ADA.IO_EXCEPTIONS.STATUS_ERROR", 0 }
export @__ada_exc_mode_error       = data align 1 { "ADA.IO_EXCEPTIONS.MODE_ERROR", 0 }
export @__ada_exc_name_error       = data align 1 { "ADA.IO_EXCEPTIONS.NAME_ERROR", 0 }
export @__ada_exc_use_error        = data align 1 { "ADA.IO_EXCEPTIONS.USE_ERROR", 0 }
export @__ada_exc_device_error     = data align 1 { "ADA.IO_EXCEPTIONS.DEVICE_ERROR", 0 }
export @__ada_exc_end_error        = data align 1 { "ADA.IO_EXCEPTIONS.END_ERROR", 0 }
export @__ada_exc_data_error       = data align 1 { "ADA.IO_EXCEPTIONS.DATA_ERROR", 0 }
export @__ada_exc_layout_error     = data align 1 { "ADA.IO_EXCEPTIONS.LAYOUT_ERROR", 0 }
export @__ada_exc_time_error       = data align 1 { "ADA.CALENDAR.TIME_ERROR", 0 }
export @__ada_exc_tag_error        = data align 1 { "ADA.TAGS.TAG_ERROR", 0 }
export @__ada_exc_argument_error   = data align 1 { "ADA.NUMERICS.ARGUMENT_ERROR", 0 }
export @__ada_exc_index_error      = data align 1 { "ADA.STRINGS.INDEX_ERROR", 0 }
export @__ada_exc_length_error     = data align 1 { "ADA.STRINGS.LENGTH_ERROR", 0 }
export @__ada_exc_pattern_error     = data align 1 { "ADA.STRINGS.PATTERN_ERROR", 0 }
export @__ada_exc_translation_error = data align 1 { "ADA.STRINGS.TRANSLATION_ERROR", 0 }
export @__ada_exc_terminator_error  = data align 1 { "INTERFACES.C.TERMINATOR_ERROR", 0 }
export @__ada_exc_abort             = data align 1 { "__ADA_ABORT_SIGNAL", 0 }
export @__ada_exc_dereference_error = data align 1 { "INTERFACES.C.STRINGS.DEREFERENCE_ERROR", 0 }
export @__ada_exc_pointer_error     = data align 1 { "INTERFACES.C.POINTERS.POINTER_ERROR", 0 }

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
    ptr @__ada_exc_time_error,
    ptr @__ada_exc_tag_error,
    ptr @__ada_exc_argument_error,
    ptr @__ada_exc_index_error,
    ptr @__ada_exc_length_error,
    ptr @__ada_exc_pattern_error,
    ptr @__ada_exc_translation_error,
    ptr @__ada_exc_terminator_error,
    ptr @__ada_exc_abort,
    ptr @__ada_exc_dereference_error,
    ptr @__ada_exc_pointer_error
}

@__ada_raised_pfx  = data align 1 { "raised " }
@__ada_colon_sp    = data align 1 { " : " }
@__ada_unknown_exc = data align 1 { "UNKNOWN_EXCEPTION", 0 }
@__ada_nl_byte     = data align 1 { "\n" }

// Thread-local active Exception_Occurrence + runtime TLS slots
@__ada_tls_occ   = tls @AdaExcOcc = zeroinit, align 8
@__ada_tls_slots = tls [16 x i64] = zeroinit, align 8

// Immutable static occurrences (272 bytes = sizeof(@AdaExcOcc)) so stack-overflow
// signal delivery and abort unwinding never alias the mutable @__ada_tls_occ buffer.
@__ada_stk_ovf_occ = data align 8 {
    ptr @__ada_exc_storage_error,
    zeroinit 264
}
@__ada_abort_occ = data align 8 {
    ptr @__ada_exc_abort,
    zeroinit 264
}

// Saved argv/argc globals for Ada.Command_Line
export @__ada_argc = global i32 = 0, align 4
export @__ada_argv = global ptr = null, align 8

// Lazily initialized global runtime mutexes (0=Tags, 1=IO, 2=Conc)
@__ada_rt_mutexes = global [4 x i64] = zeroinit, align 8

// =========================================================================
// Exception Raise, Occurrence Helpers & Unhandled Exception Handler
// =========================================================================

export func @__ada_set_cmd_args(%argc: i32, %argv: ptr) -> void cc "c" {
.entry:
    %pa = addr @__ada_argc
    store.i32 %argc, %pa, align 4
    %pv = addr @__ada_argv
    store.ptr %argv, %pv, align 8
    ret
}

export func @__ada_raise_msg(%id: ptr, %msg: ptr, %len: i32) -> void cc "c" noreturn {
.entry:
    %abt_id = addr @__ada_exc_abort
    %is_abt = cmp_eq.ptr %id, %abt_id
    br %is_abt, .raise_abt, .raise_normal
.raise_abt:
    %aocc = addr @__ada_abort_occ
    call @__pir_unwind_resume(%aocc)
    call @__pir_os_abort()
    unreachable
.raise_normal:
    %occ = addr @__ada_tls_occ
    %idp = field_ptr @AdaExcOcc, %occ, 0
    store.ptr %id, %idp, align 8
    %neg = cmp_lt_s.i32 %len, 0
    %z = select.i32 %neg, 0, %len
    %gt = cmp_gt_s.i32 %z, 255
    %clamped = select.i32 %gt, 255, %z
    %is_null = cmp_eq.ptr %msg, 0
    %final_len = select.i32 %is_null, 0, %clamped
    %lp = field_ptr @AdaExcOcc, %occ, 1
    store.i32 %final_len, %lp, align 4
    %mb = field_ptr @AdaExcOcc, %occ, 3
    %has_m = cmp_gt_s.i32 %final_len, 0
    br %has_m, .copy_msg, .zero_nul
.copy_msg:
    %n64 = sext.i64 %final_len
    memcpy %mb, %msg, %n64, align 1
    jmp .zero_nul
.zero_nul:
    %z64 = sext.i64 %final_len
    %np = ptr_add.i64 %mb, %z64
    store.i8 0, %np, align 1
    call @__pir_unwind_resume(%occ)
    call @__pir_os_abort()
    unreachable
}

export func @__ada_raise(%id: ptr) -> void cc "c" noreturn {
.entry:
    call @__ada_raise_msg(%id, null, 0)
    unreachable
}

export func @__ada_reraise_occ(%occ: ptr) -> void cc "c" {
.entry:
    %is_null = cmp_eq.ptr %occ, 0
    br %is_null, .ret_clean, .chk_id
.chk_id:
    %id = load.ptr %occ, align 8
    %id_null = cmp_eq.ptr %id, 0
    br %id_null, .ret_clean, .chk_abt
.chk_abt:
    %abt_id = addr @__ada_exc_abort
    %is_abt = cmp_eq.ptr %id, %abt_id
    br %is_abt, .do_abt, .chk_stk
.do_abt:
    %aocc = addr @__ada_abort_occ
    call @__pir_unwind_resume(%aocc)
    call @__pir_os_abort()
    unreachable
.chk_stk:
    %socc = addr @__ada_stk_ovf_occ
    %is_stk = cmp_eq.ptr %occ, %socc
    br %is_stk, .do_stk, .copy
.do_stk:
    call @__pir_unwind_resume(%socc)
    call @__pir_os_abort()
    unreachable
.ret_clean:
    ret
.copy:
    %tls = addr @__ada_tls_occ
    %same = cmp_eq.ptr %occ, %tls
    br %same, .do_raise, .do_copy
.do_copy:
    // Copy field-by-field via @AdaExcOcc layout so both 32-bit (268B) and 64-bit (272B) are exact
    %c_id = load.ptr %occ, align 8
    %d_idp = field_ptr @AdaExcOcc, %tls, 0
    store.ptr %c_id, %d_idp, align 8
    %s_lp = field_ptr @AdaExcOcc, %occ, 1
    %c_len = load.i32 %s_lp, align 4
    %d_lp = field_ptr @AdaExcOcc, %tls, 1
    store.i32 %c_len, %d_lp, align 4
    %s_pp = field_ptr @AdaExcOcc, %occ, 2
    %c_pad = load.i32 %s_pp, align 4
    %d_pp = field_ptr @AdaExcOcc, %tls, 2
    store.i32 %c_pad, %d_pp, align 4
    %s_mb = field_ptr @AdaExcOcc, %occ, 3
    %d_mb = field_ptr @AdaExcOcc, %tls, 3
    memcpy %d_mb, %s_mb, 256, align 1
    jmp .do_raise
.do_raise:
    call @__pir_unwind_resume(%tls)
    call @__pir_os_abort()
    unreachable
}

export func @ada_pir_raise_occ(%occ: i64) -> void cc "c" {
.entry:
    %p = inttoptr.ptr %occ
    call @__ada_reraise_occ(%p)
    ret
}

export func @__ada_occ_id(%occ: ptr) -> ptr cc "c" {
.entry:
    %is_null = cmp_eq.ptr %occ, 0
    br %is_null, .ret_null, .ok
.ret_null:
    ret null
.ok:
    %p = load.ptr %occ, align 8
    ret %p
}

export func @__ada_occ_msg_ptr(%occ: ptr) -> ptr cc "c" {
.entry:
    %is_null = cmp_eq.ptr %occ, 0
    br %is_null, .ret_null, .ok
.ret_null:
    ret null
.ok:
    %mb = field_ptr @AdaExcOcc, %occ, 3
    ret %mb
}

export func @__ada_occ_msg_len(%occ: ptr) -> i32 cc "c" {
.entry:
    %is_null = cmp_eq.ptr %occ, 0
    br %is_null, .ret_z, .ok
.ret_z:
    ret 0
.ok:
    %lp = field_ptr @AdaExcOcc, %occ, 1
    %v = load.i32 %lp, align 4
    ret %v
}

export func @__ada_unhandled_exception(%exn: ptr) -> void cc "c" noreturn {
.entry:
    %isnull = cmp_eq.ptr %exn, 0
    br %isnull, .use_unk, .read_id
.read_id:
    %id = load.ptr %exn, align 8
    %id_null = cmp_eq.ptr %id, 0
    br %id_null, .use_unk, .got_id(%id)
.use_unk:
    %unk = addr @__ada_unknown_exc
    jmp .got_id(%unk)
.got_id(%nm: ptr):
    %pfx = addr @__ada_raised_pfx
    %w1 = call @__pir_os_fd_write(2, %pfx, 7)
    jmp .len_loop(0, %nm)
.len_loop(%i: i64, %s: ptr):
    %cp = ptr_add.i64 %s, %i
    %ch = load.i8 %cp, align 1
    %done = cmp_eq.i8 %ch, 0
    br %done, .len_done(%i, %s), .len_next(%i, %s)
.len_next(%j: i64, %s2: ptr):
    %jn = add.i64 %j, 1
    jmp .len_loop(%jn, %s2)
.len_done(%n: i64, %s3: ptr):
    %w2 = call @__pir_os_fd_write(2, %s3, %n)
    br %isnull, .finish, .chk_msg
.chk_msg:
    %ml = call @__ada_occ_msg_len(%exn)
    %has_m = cmp_gt_s.i32 %ml, 0
    br %has_m, .print_msg(%ml), .finish
.print_msg(%ml2: i32):
    %cs = addr @__ada_colon_sp
    %w3 = call @__pir_os_fd_write(2, %cs, 3)
    %mp = call @__ada_occ_msg_ptr(%exn)
    %ml64 = sext.i64 %ml2
    %w4 = call @__pir_os_fd_write(2, %mp, %ml64)
    jmp .finish
.finish:
    %nl = addr @__ada_nl_byte
    %w5 = call @__pir_os_fd_write(2, %nl, 1)
    call @__pir_os_exit(1)
    unreachable
}

export func @__pir_rt_early_init() -> void cc "c" {
.entry:
    %occ = addr @__ada_stk_ovf_occ
    call @__pir_os_set_stack_overflow_tag(%occ)
    %tok = call @__pir_os_stack_guard_install()
    ret
}

export func @ada_pir_tls_occ_addr() -> i64 cc "c" {
.entry:
    %p = addr @__ada_tls_occ
    %r = ptrtoint.i64 %p
    ret %r
}

export func @ada_pir_exc_tag(%id: i32) -> i64 cc "c" {
.entry:
    %lo = cmp_lt_s.i32 %id, 0
    %hi = cmp_gt_s.i32 %id, 23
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

// =========================================================================
// Ada.Tags O(1) Class-Wide Membership & Tag Queries
// =========================================================================

// Returns 1 if Obj_Tag is in Target_Tag'Class, else 0
export func @__ada_tag_is_descendant(%obj_tag: ptr, %target_tag: ptr) -> i8 cc "c" {
.entry:
    %n1 = cmp_eq.ptr %obj_tag, 0
    %n2 = cmp_eq.ptr %target_tag, 0
    %nb = or.i8 %n1, %n2
    br %nb, .ret_false, .chk_eq
.chk_eq:
    %eq = cmp_eq.ptr %obj_tag, %target_tag
    br %eq, .ret_true, .chk_depth
.chk_depth:
    %odp = field_ptr @AdaTagRec, %obj_tag, 4
    %od = load.i32 %odp, align 4
    %tdp = field_ptr @AdaTagRec, %target_tag, 4
    %td = load.i32 %tdp, align 4
    %too_shallow = cmp_lt_s.i32 %od, %td
    br %too_shallow, .ret_false, .chk_anc
.chk_anc:
    %ap_ptr = field_ptr @AdaTagRec, %obj_tag, 3
    %ancs = load.ptr %ap_ptr, align 4
    %anull = cmp_eq.ptr %ancs, 0
    br %anull, .ret_false, .load_anc
.load_anc:
    %idx = sext.i64 %td
    %slot = elem_ptr ptr, %ancs, %idx
    %anc = load.ptr %slot, align 4
    %match = cmp_eq.ptr %anc, %target_tag
    ret %match
.ret_true:
    ret 1
.ret_false:
    ret 0
}

export func @__ada_tag_size(%tag: ptr) -> i64 cc "c" {
.entry:
    %sp = field_ptr @AdaTagRec, %tag, 6
    %sz = load.i64 %sp, align 8
    ret %sz
}

export func @__ada_tag_vtable(%tag: ptr) -> ptr cc "c" {
.entry:
    %vp = field_ptr @AdaTagRec, %tag, 7
    %vt = load.ptr %vp, align 8
    ret %vt
}

export func @__ada_tag_expanded_name(%tag: ptr) -> ptr cc "c" {
.entry:
    %is_null = cmp_eq.ptr %tag, 0
    br %is_null, .raise_te, .ok
.raise_te:
    %te = addr @__ada_exc_tag_error
    call @__ada_raise(%te)
    unreachable
.ok:
    %np = field_ptr @AdaTagRec, %tag, 1
    %nm = load.ptr %np, align 8
    ret %nm
}

export func @__ada_tag_external_tag(%tag: ptr) -> ptr cc "c" {
.entry:
    %is_null = cmp_eq.ptr %tag, 0
    br %is_null, .raise_te, .ok
.raise_te:
    %te = addr @__ada_exc_tag_error
    call @__ada_raise(%te)
    unreachable
.ok:
    %ep = field_ptr @AdaTagRec, %tag, 0
    %ex = load.ptr %ep, align 8
    ret %ex
}

// =========================================================================
// Atomics, TLS, Raw Memory, Bitwise & Exact i128 Primitives
// =========================================================================

export func @ada_pir_get_rt_mutex(%slot: i32, %rec: i32) -> i64 cc "c" {
.entry:
    %tbl = addr @__ada_rt_mutexes
    %idx = sext.i64 %slot
    %ep = elem_ptr i64, %tbl, %idx
    %cur = atomic_load.i64 %ep [acquire]
    %has = cmp_ne.i64 %cur, 0
    br %has, .ret_cur(%cur), .init
.ret_cur(%res: i64):
    ret %res
.init:
    %mp = call @__pir_os_mutex_new(%rec)
    %mi = ptrtoint.i64 %mp
    %old, %ok = atomic_cmpxchg.i64 %ep, 0, %mi [acq_rel, acquire]
    br %ok, .ret_cur(%mi), .lost(%mp, %old)
.lost(%dup: ptr, %winner: i64):
    call @__pir_os_mutex_free(%dup)
    ret %winner
}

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

export func @ada_pir_atc_active_delta(%d: i32) -> void cc "c" {
.entry:
    %p = addr @__ada_atc_active
    %old = atomic_rmw.add.i32 %p, %d [acq_rel]
    ret
}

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
// Indirect Dispatch Primitives (Task Body, Finalizer, Protected Barriers/Entries)
// =========================================================================

extern func @__ada95_task_trampoline(%arg: ptr) -> void cc "c"

export func @ada_pir_task_trampoline_addr() -> i64 cc "c" {
.entry:
    %p = addr @__ada95_task_trampoline
    %r = ptrtoint.i64 %p
    ret %r
}

export func @ada_pir_call_task_body(%fn: i64, %env: i64, %self: i64) -> void cc "c" {
.entry:
    %fp = inttoptr.ptr %fn
    %ep = inttoptr.ptr %env
    %sp = inttoptr.ptr %self
    invoke_indirect @AdaTaskBodySig, %fp(%ep, %sp) then .ok unwind .caught(exn)
.caught(%exn: ptr):
    jmp .ok
.ok:
    ret
}

export func @ada_pir_call_finalizer(%fn: i64, %obj: i64) -> void cc "c" {
.entry:
    %fp = inttoptr.ptr %fn
    %op = inttoptr.ptr %obj
    call_indirect @AdaFinalizerSig, %fp(%op)
    ret
}

// Base Ada.Finalization empty default primitive stubs (for vtable slots)
export func @ada_ada__finalization_initialize_p_controlled(%obj: ptr) -> void cc "c" {
.entry:
    ret
}

export func @ada_ada__finalization_adjust_p_controlled(%obj: ptr) -> void cc "c" {
.entry:
    ret
}

export func @ada_ada__finalization_finalize_p_controlled(%obj: ptr) -> void cc "c" {
.entry:
    ret
}

export func @ada_ada__finalization_initialize_p_limited_controlled(%obj: ptr) -> void cc "c" {
.entry:
    ret
}

export func @ada_ada__finalization_finalize_p_limited_controlled(%obj: ptr) -> void cc "c" {
.entry:
    ret
}

export func @ada_pir_call_prot_barrier_idx(%fn: ptr, %obj: ptr, %idx: i32) -> i32 cc "c" {
.entry:
    %b = call_indirect @AdaProtBarrierIdxSig, %fn(%obj, %idx)
    %r = zext.i32 %b
    ret %r
}

export func @ada_pir_call_prot_entry_idx(%fn: ptr, %obj: ptr, %pkt: ptr, %idx: i32, %exc_out: ptr) -> i32 cc "c" {
.entry:
    %r = call_indirect @AdaProtEntryIdxSig, %fn(%obj, %pkt, %idx, %exc_out)
    ret %r
}

// =========================================================================
// Elementary Math & Float Rounding Wrappers (Ada.Numerics + Annex K)
// =========================================================================

export func @__ada_f64_sin(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @sin(%x)
    ret %r
}

export func @__ada_f64_cos(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @cos(%x)
    ret %r
}

export func @__ada_f64_tan(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @tan(%x)
    ret %r
}

export func @__ada_f64_asin(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @asin(%x)
    ret %r
}

export func @__ada_f64_acos(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @acos(%x)
    ret %r
}

export func @__ada_f64_atan(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @atan(%x)
    ret %r
}

export func @__ada_f64_atan2(%y: f64, %x: f64) -> f64 cc "c" {
.entry:
    %r = call @atan2(%y, %x)
    ret %r
}

export func @__ada_f64_sinh(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @sinh(%x)
    ret %r
}

export func @__ada_f64_cosh(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @cosh(%x)
    ret %r
}

export func @__ada_f64_tanh(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @tanh(%x)
    ret %r
}

export func @__ada_f64_exp(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @exp(%x)
    ret %r
}

export func @__ada_f64_log(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @log(%x)
    ret %r
}

export func @__ada_f64_sqrt(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @sqrt(%x)
    ret %r
}

export func @__ada_f64_pow(%x: f64, %y: f64) -> f64 cc "c" {
.entry:
    %r = call @pow(%x, %y)
    ret %r
}

export func @__ada_f64_floor(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @floor(%x)
    ret %r
}

export func @__ada_f64_ceil(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @ceil(%x)
    ret %r
}

export func @__ada_f64_trunc(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @trunc(%x)
    ret %r
}

export func @__ada_f64_round(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @round(%x)
    ret %r
}

export func @__ada_f64_rint(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @rint(%x)
    ret %r
}

export func @__ada_f64_remainder(%x: f64, %y: f64) -> f64 cc "c" {
.entry:
    %is_z = fcmp_oeq.f64 %y, 0.0
    br %is_z, .div_zero, .ok
.div_zero:
    %ce = addr @__ada_exc_constraint_error
    call @__ada_raise_msg(%ce, null, 0)
    unreachable
.ok:
    %r = call @remainder(%x, %y)
    ret %r
}

export func @__ada_f64_nextafter(%x: f64, %y: f64) -> f64 cc "c" {
.entry:
    %r = call @nextafter(%x, %y)
    ret %r
}

export func @__ada_f64_copysign(%x: f64, %y: f64) -> f64 cc "c" {
.entry:
    %r = call @copysign(%x, %y)
    ret %r
}

export func @__ada_f64_frexp_exp(%x: f64) -> i32 cc "c" {
.entry:
    %ep = alloca i32, align 4
    %is_z = fcmp_oeq.f64 %x, 0.0
    br %is_z, .ret_z, .do_call
.ret_z:
    ret 0
.do_call:
    %f = call @frexp(%x, %ep)
    %e = load.i32 %ep, align 4
    ret %e
}

export func @__ada_f64_frexp_frac(%x: f64) -> f64 cc "c" {
.entry:
    %ep = alloca i32, align 4
    %is_z = fcmp_oeq.f64 %x, 0.0
    br %is_z, .ret_z, .do_call
.ret_z:
    ret %x
.do_call:
    %f = call @frexp(%x, %ep)
    ret %f
}

export func @__ada_f64_ldexp(%x: f64, %n: i32) -> f64 cc "c" {
.entry:
    %r = call @ldexp(%x, %n)
    ret %r
}

export func @__ada_f64_leading_part(%x: f64, %digs: i32) -> f64 cc "c" {
.entry:
    %ep = alloca i32, align 4
    %bad = cmp_le_s.i32 %digs, 0
    br %bad, .raise_ce, .chk_zero
.raise_ce:
    %ce = addr @__ada_exc_constraint_error
    call @__ada_raise_msg(%ce, null, 0)
    unreachable
.chk_zero:
    %is_z = fcmp_oeq.f64 %x, 0.0
    br %is_z, .ret_same, .chk_full
.chk_full:
    %full = cmp_ge_s.i32 %digs, 53
    br %full, .ret_same, .chk_exp
.ret_same:
    ret %x
.chk_exp:
    %bits = bitcast.i64 %x
    %exp_raw = shr.i64 %bits, 52
    %exp = and.i64 %exp_raw, 2047
    %is_inf_nan = cmp_eq.i64 %exp, 2047
    br %is_inf_nan, .ret_same, .chk_sub
.chk_sub:
    %is_sub = cmp_eq.i64 %exp, 0
    br %is_sub, .do_sub, .do_mask(%bits)
.do_sub:
    %frac = call @frexp(%x, %ep)
    %e = load.i32 %ep, align 4
    %fbits = bitcast.i64 %frac
    %sh32s = sub.i32 53, %digs
    %sh64s = sext.i64 %sh32s
    %masks = shl.i64 -1, %sh64s
    %fmasked = and.i64 %fbits, %masks
    %fres = bitcast.f64 %fmasked
    %sres = call @ldexp(%fres, %e)
    ret %sres
.do_mask(%nbits: i64):
    %sh32 = sub.i32 53, %digs
    %sh64 = sext.i64 %sh32
    %mask = shl.i64 -1, %sh64
    %masked = and.i64 %nbits, %mask
    %res = bitcast.f64 %masked
    ret %res
}

export func @__ada_f64_asinh(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @asinh(%x)
    ret %r
}

export func @__ada_f64_acosh(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @acosh(%x)
    ret %r
}

export func @__ada_f64_atanh(%x: f64) -> f64 cc "c" {
.entry:
    %r = call @atanh(%x)
    ret %r
}

export func @ada_pir_fptosi_i64(%x: f64) -> i64 cc "c" {
.entry:
    %r = fptosi.i64 %x
    ret %r
}

// Ada.Strings.Unbounded controlled primitives ({ _tag(0), Data(8), Len(16), Cap(20) })
export func @ada_ada__strings__unbounded_initialize_p_unbounded_string(%obj: ptr) -> void cc "c" {
.entry:
    %p_data = ptr_add.i64 %obj, 8
    store.ptr null, %p_data, align 8
    %p_len = ptr_add.i64 %obj, 16
    store.i32 0, %p_len, align 4
    %p_cap = ptr_add.i64 %obj, 20
    store.i32 0, %p_cap, align 4
    ret
}

export func @ada_ada__strings__unbounded_adjust_p_unbounded_string(%obj: ptr) -> void cc "c" {
.entry:
    %p_data = ptr_add.i64 %obj, 8
    %old = load.ptr %p_data, align 8
    %p_len = ptr_add.i64 %obj, 16
    %len32 = load.i32 %p_len, align 4
    %is_null = cmp_eq.ptr %old, null
    br %is_null, .done, .chk_len
.chk_len:
    %has_len = cmp_gt_s.i32 %len32, 0
    br %has_len, .copy, .clear
.copy:
    %len64 = sext.i64 %len32
    %nbuf = call @__pir_os_alloc(%len64)
    memcpy %nbuf, %old, %len64, align 1
    store.ptr %nbuf, %p_data, align 8
    %p_cap = ptr_add.i64 %obj, 20
    store.i32 %len32, %p_cap, align 4
    ret
.clear:
    store.ptr null, %p_data, align 8
    %p_cap2 = ptr_add.i64 %obj, 20
    store.i32 0, %p_cap2, align 4
    ret
.done:
    ret
}

export func @ada_ada__strings__unbounded_finalize_p_unbounded_string(%obj: ptr) -> void cc "c" {
.entry:
    %p_data = ptr_add.i64 %obj, 8
    %old = load.ptr %p_data, align 8
    %is_null = cmp_eq.ptr %old, null
    br %is_null, .done, .do_free
.do_free:
    call @__pir_os_free(%old)
    store.ptr null, %p_data, align 8
    %p_len = ptr_add.i64 %obj, 16
    store.i32 0, %p_len, align 4
    %p_cap = ptr_add.i64 %obj, 20
    store.i32 0, %p_cap, align 4
    ret
.done:
    ret
}
