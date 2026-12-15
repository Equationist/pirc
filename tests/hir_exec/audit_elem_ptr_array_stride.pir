; MODE: HIR
; EXPECT_RET: 42
; Regression (Audit Spec Q1): elem_ptr with an array type operand indexes the
; array's elements with stride align_up(sizeof(E), alignof(E)); non-array types
; index with stride align_up(sizeof(T), alignof(T)).

.target "x86_64-unknown-linux-gnu"

.type @Arr4, array, 4, i32
.type @Pair, struct
    .field i32
    .field i32
.endtype

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = alloca array(4, i32), align 4
    %p0 = elem_ptr array(4, i32), %a, 0
    %p1 = elem_ptr array(4, i32), %a, 1
    %i0 = ptrtoint.i64 %p0
    %i1 = ptrtoint.i64 %p1
    %d_anon = sub.i64 %i1, %i0
    %ok1 = cmp_eq.i64 %d_anon, 4
    br %ok1, check_named, fail

check_named:
    %q0 = elem_ptr @Arr4, %a, 0
    %q1 = elem_ptr @Arr4, %a, 1
    %j0 = ptrtoint.i64 %q0
    %j1 = ptrtoint.i64 %q1
    %d_named = sub.i64 %j1, %j0
    %ok2 = cmp_eq.i64 %d_named, 4
    br %ok2, check_struct, fail

check_struct:
    %b = alloca array(2, @Pair), align 4
    %s0 = elem_ptr @Pair, %b, 0
    %s1 = elem_ptr @Pair, %b, 1
    %k0 = ptrtoint.i64 %s0
    %k1 = ptrtoint.i64 %s1
    %d_struct = sub.i64 %k1, %k0
    %ok3 = cmp_eq.i64 %d_struct, 8
    br %ok3, ok_exit, fail

ok_exit:
    ret 42

fail:
    ret 1
.endproc
