; Copyright (c) 2026 Ummon Karpe
; SPDX-License-Identifier: MIT
;
; Minimal pure-PIR runtime for executing D programs under `pirc --interp`.
; Uses only libc shims built into pirc's LIR interpreter and PIR memory intrinsics.

.proc extern @calloc (%n: i64, %sz: i64) : ptr, cc "c"
.proc extern @malloc (%sz: i64) : ptr, cc "c"
.proc extern @memcmp (%a: ptr, %b: ptr, %n: i64) : i32, cc "c", signext
.proc extern @exit (%code: i32 signext) : void, cc "c", noreturn

.proc export @_d_oom_error () : void, cc "c", noreturn
entry:
    call @exit(1)
    unreachable
.endproc

.proc export @_d_allocmemory (%sz: i64) : ptr, cc "c"
entry:
    %is0 = cmp_eq.i64 %sz, 0
    %n = select.i64 %is0, 1, %sz
    %p = call @calloc(1, %n)
    ret %p
.endproc

.proc export @_d_arraydup (%elemSize: i64, %src: ptr, %len: i64) : ptr, cc "c"
entry:
    %bytes = mul.i64 %len, %elemSize
    %alloc = add.i64 %bytes, 1
    %p = call @malloc(%alloc)
    %has = cmp_ne.i64 %bytes, 0
    br %has, copy, done
copy:
    memcpy %p, %src, %bytes, align 1
    jmp done
done:
    %end = ptr_add.i64 %p, %bytes
    store.i8 0, %end, align 1
    ret %p
.endproc

.proc export @_d_arrayappendcTX (%elemSize: i64, %arr: ptr, %n: i64) : ptr, cc "c"
entry:
    %old_len = load.i64 %arr, align 8
    %ptr_slot = ptr_add.i64 %arr, 8
    %old_ptr = load.ptr %ptr_slot, align 8
    %new_len = add.i64 %old_len, %n
    %old_bytes = mul.i64 %old_len, %elemSize
    %new_bytes = mul.i64 %new_len, %elemSize
    %alloc = add.i64 %new_bytes, 1
    %p = call @malloc(%alloc)
    memset %p, 0, %alloc, align 1
    %has = cmp_ne.i64 %old_bytes, 0
    br %has, copy, store_back
copy:
    memcpy %p, %old_ptr, %old_bytes, align 1
    jmp store_back
store_back:
    store.i64 %new_len, %arr, align 8
    store.ptr %p, %ptr_slot, align 8
    ret %p
.endproc

.proc export @_d_arraysetlengthT (%elemSize: i64, %newLen: i64, %arr: ptr) : ptr, cc "c"
entry:
    %old_len = load.i64 %arr, align 8
    %ptr_slot = ptr_add.i64 %arr, 8
    %old_ptr = load.ptr %ptr_slot, align 8
    %shrink = cmp_le_u.i64 %newLen, %old_len
    br %shrink, do_shrink, do_grow
do_shrink:
    store.i64 %newLen, %arr, align 8
    ret %old_ptr
do_grow:
    %old_bytes = mul.i64 %old_len, %elemSize
    %new_bytes = mul.i64 %newLen, %elemSize
    %alloc = add.i64 %new_bytes, 1
    %p = call @malloc(%alloc)
    memset %p, 0, %alloc, align 1
    %has = cmp_ne.i64 %old_bytes, 0
    br %has, copy, done
copy:
    memcpy %p, %old_ptr, %old_bytes, align 1
    jmp done
done:
    store.i64 %newLen, %arr, align 8
    store.ptr %p, %ptr_slot, align 8
    ret %p
.endproc

.proc export @_d_arrayeq (%elemSize: i64, %a: ptr, %alen: i64, %b: ptr, %blen: i64) : i32, cc "c", signext
entry:
    %eq_len = cmp_eq.i64 %alen, %blen
    br %eq_len, check_zero, ret_false
check_zero:
    %is0 = cmp_eq.i64 %alen, 0
    br %is0, ret_true, do_cmp
do_cmp:
    %bytes = mul.i64 %alen, %elemSize
    %c = call @memcmp(%a, %b, %bytes)
    %eq = cmp_eq.i32 %c, 0
    %res = zext.i32 %eq
    ret %res
ret_true:
    ret 1
ret_false:
    ret 0
.endproc

.proc export @_d_newclass (%ci: ptr) : ptr, cc "c"
entry:
    %len_ptr = ptr_add.i64 %ci, 16
    %sz = load.i64 %len_ptr, align 8
    %init_ptr_slot = ptr_add.i64 %ci, 24
    %init_ptr = load.ptr %init_ptr_slot, align 8
    %too_small = cmp_lt_u.i64 %sz, 16
    %alloc_sz = select.i64 %too_small, 16, %sz
    %obj = call @calloc(1, %alloc_sz)
    %has_init = cmp_ne.ptr %init_ptr, null
    br %has_init, copy_init, done
copy_init:
    memcpy %obj, %init_ptr, %sz, align 1
    jmp done
done:
    ret %obj
.endproc

.proc export @_d_dynamic_cast (%obj: ptr, %target: ptr) : ptr, cc "c"
entry:
    %cur_slot = alloca ptr, align 8
    %is_null = cmp_eq.ptr %obj, null
    br %is_null, ret_null, check_tgt
check_tgt:
    %tgt_null = cmp_eq.ptr %target, null
    br %tgt_null, ret_null, load_ci
load_ci:
    %vptr = load.ptr %obj, align 8
    %vptr_null = cmp_eq.ptr %vptr, null
    br %vptr_null, ret_null, walk_init
walk_init:
    %ci0 = load.ptr %vptr, align 8
    store.ptr %ci0, %cur_slot, align 8
    jmp walk
walk:
    %cur = load.ptr %cur_slot, align 8
    %cur_null = cmp_eq.ptr %cur, null
    br %cur_null, ret_null, cmp_ci
cmp_ci:
    %eq = cmp_eq.ptr %cur, %target
    br %eq, ret_ok, next_ci
next_ci:
    %base_p = ptr_add.i64 %cur, 80
    %base = load.ptr %base_p, align 8
    store.ptr %base, %cur_slot, align 8
    jmp walk
ret_ok:
    ret %obj
ret_null:
    ret null
.endproc

.proc export @_d_assertp (%file: ptr, %line: i32 zeroext) : void, cc "c", noreturn
entry:
    trap
.endproc

.proc export @_d_assert (%file: byval(@__d_slice), %line: i32 zeroext) : void, cc "c", noreturn
entry:
    trap
.endproc

.proc export @_d_assert_msg (%msg: byval(@__d_slice), %file: byval(@__d_slice), %line: i32 zeroext) : void, cc "c", noreturn
entry:
    trap
.endproc

.proc export @_d_arraybounds (%file: byval(@__d_slice), %line: i32 zeroext) : void, cc "c", noreturn
entry:
    trap
.endproc

.proc export @_d_switch_error (%file: byval(@__d_slice), %line: i32 zeroext) : void, cc "c", noreturn
entry:
    trap
.endproc
