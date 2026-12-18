; ARM Variants & Thumb-2 Regression Test 06: .tls globals + invoke/resume exceptions
; Exercises initialized .tls, zeroinit .tls, .tls element offsets, and shadow-stack
; exception handling (@__pir_exc_head in .tls) on targets without CP15 TPIDRURO
; (ARMv4T, ARMv5TE, ARMv6, and Cortex-M Thumb-2/Thumb-1 including uClinux).

.rodata @exc_payload, align 4
    .i32 0x12345678
    .i32 77
.enddata

.tls @tls_init_i32, i32, align 4
    .i32 42
.enddata

.tls @tls_init_i64, i64, align 8
    .i64 100000000000
.enddata

.tls @tls_zero_i32, i32, align 4
    .zero 4
.enddata

.tls @tls_arr, align 4
    .i32 10
    .i32 20
    .i32 30
    .i32 40
.enddata

.proc @bump_tls (%delta: i32) : i32, noinline, nounwind
entry:
    %p32 = addr @tls_init_i32
    %v32 = load.i32 %p32, align 4
    %n32 = add.i32 %v32, %delta
    store.i32 %n32, %p32, align 4

    %pz = addr @tls_zero_i32
    %vz = load.i32 %pz, align 4
    %nz = add.i32 %vz, 3
    store.i32 %nz, %pz, align 4

    %p64 = addr @tls_init_i64
    %v64 = load.i64 %p64, align 8
    %d64 = sext.i64 %delta
    %n64 = add.i64 %v64, %d64
    store.i64 %n64, %p64, align 8

    %pa = addr @tls_arr
    %pa2 = ptr_add.i32 %pa, 8
    %va2 = load.i32 %pa2, align 4
    %na2 = add.i32 %va2, %delta
    store.i32 %na2, %pa2, align 4

    ret %n32
.endproc

.proc @throw_if (%flag: i32, %val: i32) : i32, noinline
entry:
    %r = call @bump_tls(%val)
    %is_throw = cmp_ne.i32 %flag, 0
    br %is_throw, do_throw, ok
do_throw:
    %e = addr @exc_payload
    resume %e
ok:
    ret %r
.endproc

.proc @mid_invoke (%flag: i32, %val: i32) : i32, noinline
entry:
    invoke @throw_if(%flag, %val), then norm(ret), unwind lpad(exn)
norm (%v: i32):
    %res = add.i32 %v, 100
    ret %res
lpad (%exn: ptr):
    ; Verify TLS mutation survived before rethrowing
    %pz = addr @tls_zero_i32
    %vz = load.i32 %pz, align 4
    %nz = add.i32 %vz, 10
    store.i32 %nz, %pz, align 4
    resume %exn
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; 1. Check initial values of initialized and zeroinit .tls globals
    %p32 = addr @tls_init_i32
    %v32_0 = load.i32 %p32, align 4
    %ok1 = cmp_eq.i32 %v32_0, 42
    br %ok1, chk2, fail(1)

chk2:
    %pz = addr @tls_zero_i32
    %vz_0 = load.i32 %pz, align 4
    %ok2 = cmp_eq.i32 %vz_0, 0
    br %ok2, chk3, fail(2)

chk3:
    %p64 = addr @tls_init_i64
    %v64_0 = load.i64 %p64, align 8
    %ok3 = cmp_eq.i64 %v64_0, 100000000000
    br %ok3, chk4, fail(3)

chk4:
    %pa = addr @tls_arr
    %pa3 = ptr_add.i32 %pa, 12
    %va3_0 = load.i32 %pa3, align 4
    %ok4 = cmp_eq.i32 %va3_0, 40
    br %ok4, t_norm, fail(4)

t_norm:
    ; 2. Normal (non-throwing) invoke across mid_invoke -> throw_if
    %keep1 = const.i32 777
    %keep2 = const.i32 -12345
    invoke @mid_invoke(0, 5), then norm_ok(ret), unwind norm_bad(exn)

norm_bad (%be: ptr):
    jmp fail(5)

norm_ok (%nv: i32):
    ; tls_init_i32: 42 + 5 = 47; mid_invoke adds 100 => 147
    %ok5 = cmp_eq.i32 %nv, 147
    br %ok5, t_throw, fail(6)

t_throw:
    ; 3. Throwing invoke across 2 frames (mid_invoke rethrows)
    invoke @mid_invoke(1, 8), then throw_bad(ret), unwind caught(exn)

throw_bad (%tv: i32):
    jmp fail(7)

caught (%cexn: ptr):
    ; Check exception payload
    %w0 = load.i32 %cexn, align 4
    %ok6 = cmp_eq.i32 %w0, 0x12345678
    br %ok6, chk_pay2, fail(8)

chk_pay2:
    %p_w1 = ptr_add.i32 %cexn, 4
    %w1 = load.i32 %p_w1, align 4
    %ok7 = cmp_eq.i32 %w1, 77
    br %ok7, chk_saved, fail(9)

chk_saved:
    ; Check callee-saved locals preserved across unwind
    %ks = add.i32 %keep1, %keep2
    %ok8 = cmp_eq.i32 %ks, -11568
    br %ok8, chk_tls_final, fail(10)

chk_tls_final:
    ; tls_init_i32: 42 + 5 + 8 = 55
    %v32_f = load.i32 %p32, align 4
    %ok9 = cmp_eq.i32 %v32_f, 55
    br %ok9, chk_tls_z, fail(11)

chk_tls_z:
    ; tls_zero_i32: 0 + 3 (norm) + 3 (throw_if) + 10 (mid lpad) = 16
    %vz_f = load.i32 %pz, align 4
    %ok10 = cmp_eq.i32 %vz_f, 16
    br %ok10, chk_tls_64, fail(12)

chk_tls_64:
    ; tls_init_i64: 100000000000 + 5 + 8 = 100000000013
    %v64_f = load.i64 %p64, align 8
    %ok11 = cmp_eq.i64 %v64_f, 100000000013
    br %ok11, chk_tls_arr, fail(13)

chk_tls_arr:
    ; tls_arr[2]: 30 + 5 + 8 = 43
    %pa2 = ptr_add.i32 %pa, 8
    %va2_f = load.i32 %pa2, align 4
    %ok12 = cmp_eq.i32 %va2_f, 43
    br %ok12, done, fail(14)

done:
    ret 0

fail (%code: i32):
    ret %code
.endproc
