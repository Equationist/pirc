; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_LIR_FORBIDS: call @trap_elim
; EXPECT_LIR_CONTAINS: call @trap_keep
; Tests generalized symbolic IV bounds-check elimination, dominating symbolic
; relation propagation (including 1-step transitivity & (a-b)==0 equality),
; non-wrapping add(x, c) vs x comparison folding, and symbolic add_ovf_s elimination.

.target "aarch64-apple-darwin"

.proc extern @trap_elim () : void, cc "c", noreturn
.proc extern @trap_keep () : void, cc "c", noreturn

; 1. Symbolic counted loop [first .. last]: iv < first and iv > last must fold to 0.
.proc @sym_loop_bce (%arr: ptr, %first: i64, %last: i64) : i64, cc "c", noinline
entry:
    jmp hdr(%first, 0)
hdr (%iv: i64, %acc: i64):
    %c = cmp_le_s.i64 %iv, %last
    br %c, body, done
body:
    %lo_bad = cmp_lt_s.i64 %iv, %first
    %hi_bad = cmp_gt_s.i64 %iv, %last
    %bad = or.i8 %lo_bad, %hi_bad
    br %bad, fail, ok
fail:
    call @trap_elim()
    unreachable
ok:
    %off = sub.i64 %iv, %first
    %boff = shl.i64 %off, 3
    %p = ptr_add.i64 %arr, %boff [inbounds]
    %v = load.i64 %p, align 8
    %nacc = add.i64 %acc, %v
    %niv = add.i64 %iv, 1 [unsafe_s]
    jmp hdr(%niv, %nacc)
done:
    ret %acc
.endproc

; 2. Nested symbolic loops (lo <= i <= hi, i <= j <= hi): 1-step transitivity proves j >= lo.
;    Also tests symbolic add_ovf_s(j, 1) when j < hi -> overflow flag folds to 0.
.proc @nested_sym_bce_and_ovf (%lo: i64, %hi: i64) : i64, cc "c", noinline
entry:
    jmp outer(%lo, 0)
outer (%i: i64, %acc: i64):
    %oc = cmp_lt_s.i64 %i, %hi
    br %oc, inner(%i, %acc), done
inner (%j: i64, %jacc: i64):
    %ic = cmp_lt_s.i64 %j, %hi
    br %ic, ibody, onext
ibody:
    %jlo = cmp_lt_s.i64 %j, %lo
    %jhi = cmp_ge_s.i64 %j, %hi
    %jbad = or.i8 %jlo, %jhi
    br %jbad, ifail, iok
ifail:
    call @trap_elim()
    unreachable
iok:
    %nj, %ov = add_ovf_s.i64 %j, 1
    br %ov, ifail, iok2
iok2:
    %na = add.i64 %jacc, 1
    jmp inner(%nj, %na)
onext:
    %ni = add.i64 %i, 1 [unsafe_s]
    jmp outer(%ni, %jacc)
done:
    ret %acc
.endproc

; 3. Dominating (a - b) == 0 implies a == b, and non-wrapping cmp_lt_u(x + 1, x) folds to 0.
.proc @sym_eq_and_carry_fold (%a: i64, %b: i64) : i64, cc "c", noinline
entry:
    %d = sub.i64 %a, %b
    %z = cmp_eq.i64 %d, 0
    br %z, eq_blk, ne_blk
eq_blk:
    %lt = cmp_lt_s.i64 %a, %b
    %gt = cmp_gt_s.i64 %a, %b
    %bad = or.i8 %lt, %gt
    br %bad, bad_blk, loop_h(1, 0)
bad_blk:
    call @trap_elim()
    unreachable
loop_h (%k: i32, %s: i64):
    %ok = cmp_le_s.i32 %k, 12
    br %ok, loop_b, ret_blk
loop_b:
    %k1 = add.i32 %k, 1
    %carry = cmp_lt_u.i32 %k1, %k
    br %carry, bad_blk, loop_ok
loop_ok:
    %k64 = sext.i64 %k
    %ns = add.i64 %s, %k64
    jmp loop_h(%k1, %ns)
ret_blk:
    ret %s
ne_blk:
    ret 0
.endproc

; 4. Negative honesty check: unchecked index must retain @trap_keep.
.proc @must_keep_check (%x: i64, %lo: i64, %hi: i64) : i64, cc "c", noinline
entry:
    %bl = cmp_lt_s.i64 %x, %lo
    %bh = cmp_gt_s.i64 %x, %hi
    %bb = or.i8 %bl, %bh
    br %bb, bad, ok
bad:
    call @trap_keep()
    unreachable
ok:
    ret %x
.endproc

.proc export @main () : i32, cc "c"
entry:
    %arr = alloca.ptr 32, align 8
    %p0 = ptr_add.i64 %arr, 0
    %p1 = ptr_add.i64 %arr, 8
    %p2 = ptr_add.i64 %arr, 16
    %p3 = ptr_add.i64 %arr, 24
    store.i64 10, %p0, align 8
    store.i64 20, %p1, align 8
    store.i64 30, %p2, align 8
    store.i64 40, %p3, align 8

    %r1 = call @sym_loop_bce(%arr, 1, 4)
    %r2 = call @nested_sym_bce_and_ovf(1, 5)
    %r3 = call @sym_eq_and_carry_fold(42, 42)
    %r4 = call @must_keep_check(5, 1, 10)

    ; r1 = 100, r2 = 4+3+2+1 = 10, r3 = 78, r4 = 5 -> sum = 193
    %s1 = add.i64 %r1, %r2
    %s2 = add.i64 %s1, %r3
    %s3 = add.i64 %s2, %r4
    %ok = cmp_eq.i64 %s3, 193
    %rv = select.i32 %ok, 0, 1
    ret %rv
.endproc
