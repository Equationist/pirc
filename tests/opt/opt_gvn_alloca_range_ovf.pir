; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_LIR_FORBIDS: call @trap_elim
; EXPECT_LIR_CONTAINS: call @trap_keep
; Regression test: non-escaping local-alloca scalar value-range propagation in GVN.
;  1. Local arrays F (writes in [0, 4096]), Pnew (writes clamped to [-32768, 32767]),
;     and P (initialized by memset 0 + memmove from Pnew) have proven scalar bounds
;     across dynamic indexed loops, folding mul_ovf_s.i32 overflow traps to 0.
;  2. Soundness: an escaped local alloca (passed to an external call) or an alloca
;     with an unbounded store must NOT drop its mul_ovf_s overflow trap.

.target "aarch64-apple-darwin"

.proc extern @trap_elim () : void, cc "c", noreturn
.proc extern @trap_keep () : void, cc "c", noreturn
.proc extern @memset (ptr, i32, i64) : ptr, cc "c", nounwind
.proc extern @memmove (ptr, ptr, i64) : ptr, cc "c", nounwind

.proc @kalman_alloca_range (%n: i32, %raw: i32) : i32, cc "c", noinline
entry:
    %f    = alloca.ptr 16, align 4
    %pnew = alloca.ptr 16, align 4
    %p    = alloca.ptr 16, align 4
    call @memset(%f, 0, 16)
    call @memset(%p, 0, 16)
    store.i32 4096, %f, align 4
    %f1 = ptr_add.i64 %f, 4 [inbounds]
    store.i32 256, %f1, align 4
    jmp fill(0)
fill (%i: i32):
    %fdone = cmp_ge_s.i32 %i, 4
    br %fdone, do_copy, fill_body
fill_body:
    %v0 = add.i32 %raw, %i
    %c_hi = cmp_gt_s.i32 %v0, 32767
    %s1   = select.i32 %c_hi, 32767, %v0
    %c_lo = cmp_lt_s.i32 %v0, -32768
    %cl   = select.i32 %c_lo, -32768, %s1
    %i64  = sext.i64 %i
    %off  = shl.i64 %i64, 2
    %dst  = ptr_add.i64 %pnew, %off
    store.i32 %cl, %dst, align 4
    %ni   = add.i32 %i, 1
    jmp fill(%ni)
do_copy:
    call @memmove(%p, %pnew, 16)
    jmp dot(0, 0)
dot (%k: i32, %acc: i32):
    %ddone = cmp_ge_s.i32 %k, %n
    br %ddone, done, dot_body
dot_body:
    %km   = and.i32 %k, 3
    %k64  = sext.i64 %km
    %koff = shl.i64 %k64, 2
    %fp   = ptr_add.i64 %f, %koff
    %pp   = ptr_add.i64 %p, %koff
    %fv   = load.i32 %fp, align 4
    %pv   = load.i32 %pp, align 4
    ; F in [0, 4096] and P in [-32768, 32767] => F * P in [-134217728, 134213632] (no i32 ovf!)
    %prod, %ov = mul_ovf_s.i32 %fv, %pv
    br %ov, fail, ok
ok:
    %term = div_s.i32 %prod, 4096 [wrap]
    %nacc = add.i32 %acc, %term
    %nk   = add.i32 %k, 1
    jmp dot(%nk, %nacc)
fail:
    call @trap_elim()
    unreachable
done:
    ret %acc
.endproc

; Soundness: unbounded store into local array must keep mul_ovf_s trap intact.
.proc @unbounded_alloca (%idx: i32, %x: i32) : i32, cc "c", noinline
entry:
    %a = alloca.ptr 16, align 4
    call @memset(%a, 0, 16)
    %m = and.i32 %idx, 3
    %m64 = sext.i64 %m
    %off = shl.i64 %m64, 2
    %p = ptr_add.i64 %a, %off
    store.i32 %x, %p, align 4
    %v = load.i32 %p, align 4
    %prod, %ov = mul_ovf_s.i32 %v, 4096
    br %ov, fail, ok
fail:
    call @trap_keep()
    unreachable
ok:
    ret %prod
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; raw = 100000 -> clamped to 32767; dot(2): (4096*32767)/4096 + (256*32767)/4096 = 32767 + 2047 = 34814
    %r1 = call @kalman_alloca_range(2, 100000)
    %r2 = call @unbounded_alloca(1, 5)
    %ok1 = cmp_eq.i32 %r1, 34814
    %ok2 = cmp_eq.i32 %r2, 20480
    %all = and.i8 %ok1, %ok2
    %rv = select.i32 %all, 0, 1
    ret %rv
.endproc
