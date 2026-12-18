; OPT_LEVEL: -O3
; EXPECT_RET: 0
; EXPECT_LIR_CONTAINS: fabs.v2f64
; EXPECT_LIR_FORBIDS: vtail
; Regression test covering:
;   1. Vector PIR_OP_FABS auto-vectorization + exact-multiple dead scalar epilogue elision
;   2. Pure libm fabs() CSE + LICM hoisting
;   3. Load-dependent loop-carried pointer advance kept as a branch (no select.ptr serialization)

.target "aarch64-apple-darwin"

.proc extern @fabs (%x: f64) : f64, cc "c"

.type @Arr8, array, 8, f64
.type @Str8, array, 8, i8

.data @buf_a, @Arr8
    .f64 -1.0, 2.0, -3.0, 4.0, -5.0, 6.0, -7.0, 8.0
.enddata

.data @buf_b, @Arr8
    .zero 64
.enddata

.rodata @scan_str, @Str8
    .bytes "ab\\cd\"ef"
.enddata

; 1. Vector fabs on exact-multiple constant trip count (8 % 2 == 0):
;    must emit fabs.v2f64 and elide the scalar epilogue cleanly.
.proc @vec_fabs_exact (%dst: ptr noalias, %src: ptr noalias) : void, cc "c", noinline
entry:
    jmp hdr(0)
hdr(%i: i64):
    %c = cmp_lt_s.i64 %i, 8
    br %c, body, done
body:
    %off = shl.i64 %i, 3
    %sp = ptr_add.i64 %src, %off
    %dp = ptr_add.i64 %dst, %off
    %v = load.f64 %sp, align 8
    %a = fabs.f64 %v
    store.f64 %a, %dp, align 8
    %ni = add.i64 %i, 1
    jmp hdr(%ni)
done:
    ret
.endproc

; 2. Pure libm fabs() repeated inside loop -> hoisted & CSE'd across iterations.
.proc @pure_libm_hoist (%x: f64, %n: i64) : f64, cc "c", noinline
entry:
    jmp hdr(0, 0.0)
hdr(%i: i64, %acc: f64):
    %c = cmp_lt_s.i64 %i, %n
    br %c, body, done
body:
    %a1 = call @fabs(%x)
    %a2 = call @fabs(%x)
    %s = fadd.f64 %a1, %a2
    %na = fadd.f64 %acc, %s
    %ni = add.i64 %i, 1
    jmp hdr(%ni, %na)
done:
    ret %acc
.endproc

; 3. Load-dependent conditional pointer advance in string scan loop.
.proc @scan_quote (%p0: ptr, %end: ptr) : i64, cc "c", noinline
entry:
    jmp hdr(%p0, 0)
hdr(%p: ptr, %cnt: i64):
    %ok = cmp_lt_u.ptr %p, %end
    br %ok, body, done
body:
    %ch = load.i8 %p, align 1
    %p1 = ptr_add.i64 %p, 1
    %is_q = cmp_eq.i8 %ch, 34
    br %is_q, done, check_esc
check_esc:
    %is_e = cmp_eq.i8 %ch, 92
    br %is_e, esc, next(%p1)
esc:
    %p2 = ptr_add.i64 %p1, 1
    jmp next(%p2)
next(%pn: ptr):
    %nc = add.i64 %cnt, 1
    jmp hdr(%pn, %nc)
done:
    ret %cnt
.endproc

.proc export @main () : i32, cc "c"
entry:
    %a = addr @buf_a
    %b = addr @buf_b
    call @vec_fabs_exact(%b, %a)
    ; buf_b[0]=1.0, buf_b[7]=8.0 -> sum=9.0
    %v0 = load.f64 %b, align 8
    %p7 = ptr_add.i64 %b, 56
    %v7 = load.f64 %p7, align 8
    %sum = fadd.f64 %v0, %v7
    %ok1 = fcmp_oeq.f64 %sum, 9.0
    br %ok1, chk2, fail
chk2:
    %r = call @pure_libm_hoist(-2.5, 4)
    ; 4 * (2.5 + 2.5) = 20.0
    %ok2 = fcmp_oeq.f64 %r, 20.0
    br %ok2, chk3, fail
chk3:
    %s = addr @scan_str
    %e = ptr_add.i64 %s, 8
    %n = call @scan_quote(%s, %e)
    ; "a"(0), "b"(1), "\\c"(2), "d"(3), "\"" -> stops at '"' with cnt=4
    %ok3 = cmp_eq.i64 %n, 4
    br %ok3, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
