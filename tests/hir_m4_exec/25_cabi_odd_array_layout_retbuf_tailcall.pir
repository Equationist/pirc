; MODE: HIR
; EXPECT_RET: 0
; Regression for LOW-5 (array stride gap zeroing), LOW-6 (out-of-order layout byval),
; and LOW-13 (direct_retbuf callee tailcall lowering).
.target "aarch64-apple-darwin"

.type @Odd, layout, size 5, align 4
    .at 0, i32
    .at 4, i8
.endtype
.type @Arr2, array, 2, @Odd
.type @Rev, layout, size 8, align 4
    .at 4, i32
    .at 0, i32
.endtype
.type @S4, struct
    .field i32
.endtype
.type @Empty, struct
.endtype

.proc @check_arr (%x: byval(@Arr2)) : i32, cc "c", nounwind
entry:
    %p1 = elem_ptr @Arr2, %x, 1
    %f0 = field_ptr @Odd, %p1, 0
    %v0 = load.i32 %f0, align 4
    %f1 = field_ptr @Odd, %p1, 1
    %v1 = load.i8 %f1, align 1
    %v1e = zext.i32 %v1
    %r = add.i32 %v0, %v1e
    ret %r
.endproc

.proc @check_rev (%x: byval(@Rev)) : i32, cc "c", nounwind
entry:
    %p0 = field_ptr @Rev, %x, 0
    %p1 = field_ptr @Rev, %x, 1
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %s = add.i32 %v0, %v1
    ret %s
.endproc

.proc @fill_s4 (%p: ptr) : void, nounwind
entry:
    store.i32 42, %p, align 4
    ret
.endproc

.proc @noop_empty (%p: ptr) : void, nounwind
entry:
    ret
.endproc

.proc @make_s4 (%out: retbuf(@S4)) : void, cc "c", nounwind
entry:
    tailcall @fill_s4(%out)
.endproc

.proc @make_empty (%out: retbuf(@Empty)) : void, cc "c", nounwind
entry:
    tailcall @noop_empty(%out)
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = alloca @Arr2
    %p0 = elem_ptr @Arr2, %a, 0
    %f00 = field_ptr @Odd, %p0, 0
    store.i32 100, %f00, align 4
    %f01 = field_ptr @Odd, %p0, 1
    store.i8 1, %f01, align 1
    %p1 = elem_ptr @Arr2, %a, 1
    %f10 = field_ptr @Odd, %p1, 0
    store.i32 200, %f10, align 4
    %f11 = field_ptr @Odd, %p1, 1
    store.i8 2, %f11, align 1
    %r1 = call @check_arr(%a)
    %ok1 = cmp_eq.i32 %r1, 202
    %rv = alloca @Rev
    %rp0 = field_ptr @Rev, %rv, 0
    store.i32 100, %rp0, align 4
    %rp1 = field_ptr @Rev, %rv, 1
    store.i32 23, %rp1, align 4
    %r2 = call @check_rev(%rv)
    %ok2 = cmp_eq.i32 %r2, 123
    %s4 = alloca @S4
    call @make_s4(%s4)
    %s4f = field_ptr @S4, %s4, 0
    %v4 = load.i32 %s4f, align 4
    %ok3 = cmp_eq.i32 %v4, 42
    %em = alloca @Empty
    call @make_empty(%em)
    %ok12 = and.i8 %ok1, %ok2
    %ok = and.i8 %ok12, %ok3
    %res = select.i32 %ok, 0, 42
    ret %res
.endproc
