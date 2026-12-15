; OPT_LEVEL: -O2
; EXPECT_RET: 42
; Regression: interpreter must support multiple nested @__pir_setjmp frames in
; a single CallFrame without overwriting the outer checkpoint.
.target "x86_64-unknown-linux-gnu"

.tls @__pir_exc_head, ptr, align 8
    .ptr null
.enddata

.proc extern @__pir_setjmp (ptr) : i32, cc "c", returns_twice
.proc extern @__pir_unwind_resume (ptr) : void, cc "c", noreturn

.proc export @main () : i32, cc "c"
entry:
    %e1 = alloca.ptr 4, align 4
    store.i32 12, %e1, align 4
    %e2 = alloca.ptr 4, align 4
    store.i32 30, %e2, align 4
    %got_in = alloca.ptr 4, align 4
    store.i32 0, %got_in, align 4 [volatile]

    %f1 = alloca.ptr 400, align 16
    %f2 = alloca.ptr 400, align 16
    %hd = addr @__pir_exc_head
    %old_hd = load.ptr %hd, align 8

    ; Push outer frame f1
    store.ptr %old_hd, %f1, align 8
    store.ptr %f1, %hd, align 8
    %jb1 = ptr_add.i64 %f1, 16
    %rc1 = call @__pir_setjmp(%jb1)
    %c1 = cmp_ne.i32 %rc1, 0
    br %c1, outer_catch, outer_try

outer_try:
    ; Push inner frame f2 in the same function
    store.ptr %f1, %f2, align 8
    store.ptr %f2, %hd, align 8
    %jb2 = ptr_add.i64 %f2, 16
    %rc2 = call @__pir_setjmp(%jb2)
    %c2 = cmp_ne.i32 %rc2, 0
    br %c2, inner_catch, inner_try

inner_try:
    call @__pir_unwind_resume(%e1)
    unreachable

inner_catch:
    %exn1_p = ptr_add.i64 %f2, 8
    %exn1 = load.ptr %exn1_p, align 8
    %v1 = load.i32 %exn1, align 4
    store.i32 %v1, %got_in, align 4 [volatile]
    ; Rethrow to outer frame f1 (whose checkpoint must still be intact!)
    call @__pir_unwind_resume(%e2)
    unreachable

outer_catch:
    %exn2_p = ptr_add.i64 %f1, 8
    %exn2 = load.ptr %exn2_p, align 8
    %v2 = load.i32 %exn2, align 4
    %in_v = load.i32 %got_in, align 4 [volatile]
    %res = add.i32 %in_v, %v2
    ret %res
.endproc
