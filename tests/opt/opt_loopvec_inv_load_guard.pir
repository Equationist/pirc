; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: load.v4i32
; EXPECT_RET: 0
; Tests loop-invariant scalar load runtime non-overlap guard in loop_vec:
;   1) Disjoint scalar pointer (*a_ptr) enters vectorized path cleanly.
;   2) Overlapping scalar pointer (a_ptr == &C[2]) triggers runtime guard
;      fallback to scalar loop and matches -O0 semantics exactly.

.proc @saxpy_inv (%c: ptr, %b: ptr, %a_ptr: ptr, %n: i32) : void, cc "c", noinline
entry:
    jmp loop(0)
loop (%i: i32):
    %cond = cmp_lt_s.i32 %i, %n
    br %cond, body, done
body:
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 2
    %pc = ptr_add.i64 %c, %off
    %pb = ptr_add.i64 %b, %off
    %cv = load.i32 %pc, align 4
    %bv = load.i32 %pb, align 4
    %av = load.i32 %a_ptr, align 4
    %prod = mul.i32 %av, %bv
    %sum = add.i32 %cv, %prod
    store.i32 %sum, %pc, align 4
    %inext = add.i32 %i, 1 [unsafe_s]
    jmp loop(%inext)
done:
    ret
.endproc

.proc export @main () : i32, cc "c"
entry:
    %c = alloca.ptr 64, align 16
    %b = alloca.ptr 64, align 16
    %a = alloca.ptr 4, align 4
    store.i32 3, %a, align 4
    jmp init(0)
init (%k: i32):
    %ic = cmp_lt_s.i32 %k, 16
    br %ic, ibody, idone
ibody:
    %k64 = sext.i64 %k
    %koff = shl.i64 %k64, 2
    %cp = ptr_add.i64 %c, %koff
    %bp = ptr_add.i64 %b, %koff
    %v1 = add.i32 %k, 1
    store.i32 %v1, %cp, align 4
    store.i32 2, %bp, align 4
    %kn = add.i32 %k, 1
    jmp init(%kn)
idone:
    ; Disjoint call: c[i] = (i+1) + 3*2 = i + 7
    call @saxpy_inv(%c, %b, %a, 16)
    %p2 = ptr_add.i64 %c, 8
    %c2_1 = load.i32 %p2, align 4
    ; Overlapping call: a_ptr == &c[2] (initially 9).
    ; i=0: c[0] = 7 + 9*2 = 25
    ; i=1: c[1] = 8 + 9*2 = 26
    ; i=2: c[2] = 9 + 9*2 = 27  (now *a_ptr == 27!)
    ; i=3: c[3] = 10 + 27*2 = 64
    call @saxpy_inv(%c, %b, %p2, 16)
    %p3 = ptr_add.i64 %c, 12
    %c3 = load.i32 %p3, align 4
    %ok1 = cmp_eq.i32 %c2_1, 9
    %ok2 = cmp_eq.i32 %c3, 64
    %both = and.i8 %ok1, %ok2
    %res = select.i32 %both, 0, 1
    ret %res
.endproc
