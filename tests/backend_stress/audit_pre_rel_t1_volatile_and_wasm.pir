; EXPECT_RET: 0
; Regression tests for pre-release Tier-1 audit (x86-64, ARM64, RV64, RV32, i386, WASM32):
; 1. Volatile RMW and volatile load+ALU must NOT be folded by x64/i386 CISC peepholes.
; 2. Atomic load/store must preserve volatile barrier semantics across peepholes.
; 3. Tight self-looping block and uncalled infinite self-loop lowering in WASM32.
.target "aarch64-apple-darwin"

.proc @vol_rmw_i32 (%p: ptr) : i32, cc "c", nounwind, noinline
entry:
    %slot = alloca i32, align 4
    store.i32 100, %slot, align 4 [volatile]
    %a = load.i32 %slot, align 4 [volatile]
    %b = add.i32 %a, 5
    store.i32 %b, %slot, align 4 [volatile]
    %c = load.i32 %slot, align 4 [volatile]

    %x = load.i32 %p, align 4 [volatile]
    %y = add.i32 %x, 9
    store.i32 %y, %p, align 4 [volatile]
    %z = load.i32 %p, align 4 [volatile]

    %sum = add.i32 %c, %z
    ret %sum
.endproc

.proc @vol_rmw_i64 (%p: ptr) : i64, cc "c", nounwind, noinline
entry:
    %slot = alloca i64, align 8
    store.i64 1000, %slot, align 8 [volatile]
    %a = load.i64 %slot, align 8 [volatile]
    %b = add.i64 %a, 11
    store.i64 %b, %slot, align 8 [volatile]
    %c = load.i64 %slot, align 8 [volatile]

    %x = load.i64 %p, align 8 [volatile]
    %y = add.i64 %x, 13
    store.i64 %y, %p, align 8 [volatile]
    %z = load.i64 %p, align 8 [volatile]

    %sum = add.i64 %c, %z
    ret %sum
.endproc

.proc @atomic_ldst_i32 (%p: ptr) : i32, cc "c", nounwind, noinline
entry:
    atomic_store.i32 42, %p [seq_cst]
    %v = atomic_load.i32 %p [seq_cst]
    %v2 = add.i32 %v, 8
    atomic_store.i32 %v2, %p [seq_cst]
    %v3 = atomic_load.i32 %p [seq_cst]
    ret %v3
.endproc

.proc @tight_self_loop (%n: i32) : i32, cc "c", nounwind, noinline
entry:
    jmp spin(0, 0)
spin (%i: i32, %acc: i32):
    %acc2 = add.i32 %acc, %i
    %ni = add.i32 %i, 1
    %lt = cmp_lt_s.i32 %ni, %n
    br %lt, spin(%ni, %acc2), done(%acc2)
done (%res: i32):
    ret %res
.endproc

.proc @uncalled_inf_loop () : i32, cc "c", nounwind, noinline
entry:
    jmp inf
inf:
    jmp inf
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %c32 = alloca i32, align 4
    store.i32 20, %c32, align 4 [volatile]
    %r1 = call @vol_rmw_i32(%c32)
    ; (100+5) + (20+9) = 134
    %ok1 = cmp_eq.i32 %r1, 134
    br %ok1, t2, f1

t2:
    %c64 = alloca i64, align 8
    store.i64 2000, %c64, align 8 [volatile]
    %r2 = call @vol_rmw_i64(%c64)
    ; (1000+11) + (2000+13) = 3024
    %ok2 = cmp_eq.i64 %r2, 3024
    br %ok2, t3, f2

t3:
    %ca = alloca i32, align 4
    %r3 = call @atomic_ldst_i32(%ca)
    %ok3 = cmp_eq.i32 %r3, 50
    br %ok3, t4, f3

t4:
    %r4 = call @tight_self_loop(10)
    ; 0+1+...+9 = 45
    %ok4 = cmp_eq.i32 %r4, 45
    br %ok4, pass, f4

f1:
    ret 1
f2:
    ret 2
f3:
    ret 3
f4:
    ret 4
pass:
    ret 0
.endproc
