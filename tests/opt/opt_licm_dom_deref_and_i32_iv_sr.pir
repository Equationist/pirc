; OPT_LEVEL: -O2
; EXPECT_LIR_FORBIDS: mul.i64
; EXPECT_RET: 0
; Tests:
;   1) LICM Rule 4a IV-to-pointer strength reduction for i32 [unsafe_s] IVs with
;      chained invariant column offset: ptr_add(ptr_add(B, sext(k)*stride), col).
;   2) LICM dominating-access dereferenceability hoists conditional invariant load
;      safely when no call intervenes, and does NOT speculate a load across a call
;      that may invalidate or when pointer is NULL.

.proc @noop_call () : void, cc "c", noinline
entry:
    ret
.endproc

.proc @strided_sum (%b: ptr, %col: i64, %n: i32, %flag_ptr: ptr) : i64, cc "c", noinline
entry:
    %init_f = load.i32 %flag_ptr, align 4
    jmp loop(0, 0)
loop (%k: i32, %acc: i64):
    %cond = cmp_lt_s.i32 %k, %n
    br %cond, body, done
body:
    %k64 = sext.i64 %k
    %row = mul.i64 %k64, 32
    %p0 = ptr_add.i64 %b, %row
    %p1 = ptr_add.i64 %p0, %col
    %v = load.i64 %p1, align 8
    %nz = cmp_ne.i32 %init_f, 0
    br %nz, take_f, merge(%v)
take_f:
    %f2 = load.i32 %flag_ptr, align 4
    %f64 = sext.i64 %f2
    %v2 = add.i64 %v, %f64
    jmp merge(%v2)
merge (%addv: i64):
    %nacc = add.i64 %acc, %addv
    %kn = add.i32 %k, 1 [unsafe_s]
    jmp loop(%kn, %nacc)
done:
    ret %acc
.endproc

.proc @guard_across_call (%p: ptr, %do_load: i32) : i32, cc "c", noinline
entry:
    ; Do NOT speculate load of %p (may be NULL when %do_load == 0).
    call @noop_call()
    jmp cloop(0, 0)
cloop (%i: i32, %s: i32):
    %c = cmp_lt_s.i32 %i, 4
    br %c, cbody, cdone
cbody:
    %nz = cmp_ne.i32 %do_load, 0
    br %nz, cload, cmerge(%s)
cload:
    %v = load.i32 %p, align 4
    %ns = add.i32 %s, %v
    jmp cmerge(%ns)
cmerge (%ms: i32):
    %in = add.i32 %i, 1 [unsafe_s]
    jmp cloop(%in, %ms)
cdone:
    ret %s
.endproc

.proc export @main () : i32, cc "c"
entry:
    %mat = alloca.ptr 128, align 16
    %flg = alloca.ptr 4, align 4
    store.i32 2, %flg, align 4
    jmp init(0)
init (%i: i32):
    %ic = cmp_lt_s.i32 %i, 16
    br %ic, ibody, idone
ibody:
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 3
    %p = ptr_add.i64 %mat, %off
    %v = add.i64 %i64, 1
    store.i64 %v, %p, align 8
    %in = add.i32 %i, 1
    jmp init(%in)
idone:
    ; Column 1 (byte offset 8): elements 1, 5, 9, 13 -> values 2, 6, 10, 14 (sum=32) + 4*2 = 40
    %s1 = call @strided_sum(%mat, 8, 4, %flg)
    ; Passing NULL with do_load=0 must NOT fault
    %nullp = inttoptr.ptr 0
    %s2 = call @guard_across_call(%nullp, 0)
    %ok1 = cmp_eq.i64 %s1, 40
    %ok2 = cmp_eq.i32 %s2, 0
    %ok = and.i8 %ok1, %ok2
    %retv = select.i32 %ok, 0, 1
    ret %retv
.endproc
