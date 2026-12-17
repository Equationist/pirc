; OPT_LEVEL: -O3
; EXPECT_RET: 0
; EXPECT_LIR_CONTAINS: .proc @rec_dead_sl (%n: i32) : i32
; EXPECT_LIR_CONTAINS: .proc @rec_const_bounds (%x: i32) : i32
; EXPECT_LIR_CONTAINS: .proc @tak_tco (%x: i32, %y: i32, %z: i32) : i32
; EXPECT_LIR_CONTAINS: .proc @noinline_keep (%a: i32, %b: i32) : i32
; Regression test:
;   - IPA dead-parameter elimination (including self-recursive pass-through & TCO block param collapse)
;   - IPA invariant constant-argument propagation for internal recursive functions
;   - Preservation of `noinline` function signatures
;   - -O3 bounded self-inlining of tiny non-alloca recursive functions

.target "aarch64-apple-darwin"

; 1. Tiny recursive fib with unused static link %sl: drops %sl and self-inlines at -O3.
.proc @rec_dead_sl (%sl: ptr, %n: i32) : i32, nounwind
entry:
    %base = cmp_le_s.i32 %n, 1
    br %base, done, rec
done:
    ret %n
rec:
    %n1 = sub.i32 %n, 1
    %r1 = call @rec_dead_sl(%sl, %n1)
    %n2 = sub.i32 %n, 2
    %r2 = call @rec_dead_sl(%sl, %n2)
    %sum, %ov = add_ovf_s.i32 %r1, %r2
    br %ov, fail, ok
fail:
    ret -1
ok:
    ret %sum
.endproc

; 2. Internal recursive function with invariant bounds (%lo=1, %hi=100) and unused %sl.
.proc @rec_const_bounds (%sl: ptr, %lo: i32, %hi: i32, %x: i32) : i32, nounwind
entry:
    %stop = cmp_le_s.i32 %x, %lo
    br %stop, done, step
done:
    %res = add.i32 %lo, %hi
    ret %res
step:
    %x1 = sub.i32 %x, 1
    %r1 = call @rec_const_bounds(%sl, %lo, %hi, %x1)
    %x2 = sub.i32 %x, 2
    %r2 = call @rec_const_bounds(%sl, %lo, %hi, %x2)
    %s = add.i32 %r1, %r2
    ret %s
.endproc

; 3. Tail-recursive Tak with unused %sl (TCO turns %sl into an invariant loop block param).
.proc @tak_tco (%sl: ptr, %x: i32, %y: i32, %z: i32) : i32, nounwind
entry:
    %c = cmp_lt_s.i32 %y, %x
    br %c, rec, done
rec:
    %x1 = sub.i32 %x, 1
    %t1 = call @tak_tco(%sl, %x1, %y, %z)
    %y1 = sub.i32 %y, 1
    %t2 = call @tak_tco(%sl, %y1, %z, %x)
    %z1 = sub.i32 %z, 1
    %t3 = call @tak_tco(%sl, %z1, %x, %y)
    %r = call @tak_tco(%sl, %t1, %t2, %t3)
    ret %r
done:
    ret %z
.endproc

; 4. Explicitly `noinline` internal function must NOT have parameters dropped or specialized.
.proc @noinline_keep (%a: i32, %b: i32) : i32, nounwind, noinline
entry:
    %r = add.i32 %b, 7
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %frame = alloca i64, align 8
    store.i64 0, %frame, align 8

    ; fib(12) = 144
    %f = call @rec_dead_sl(%frame, 12)
    %ok1 = cmp_eq.i32 %f, 144
    br %ok1, chk2, bad

chk2:
    ; rec_const_bounds(x): base(x<=1)=101, f(2)=202, f(3)=303, f(4)=505, f(5)=808
    %b = call @rec_const_bounds(%frame, 1, 100, 5)
    %ok2 = cmp_eq.i32 %b, 808
    br %ok2, chk3, bad

chk3:
    ; tak(12, 8, 4) = 5
    %t = call @tak_tco(%frame, 12, 8, 4)
    %ok3 = cmp_eq.i32 %t, 5
    br %ok3, chk4, bad

chk4:
    %k = call @noinline_keep(99, 35)
    %ok4 = cmp_eq.i32 %k, 42
    br %ok4, good, bad

good:
    ret 0
bad:
    ret 1
.endproc
