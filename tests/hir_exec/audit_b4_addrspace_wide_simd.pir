; MODE: HIR
; EXPECT_RET: 0
; Regression for B4:
;   Preserve non-zero pointer address space (ptr<N>) across wide-integer
;   load/store splitting, SIMD vector load/store splitting, and wide inttoptr.
.target "aarch64-apple-darwin"

.rodata @rom_i128, i128, addrspace 1, align 16
    .i128 305419896
.enddata
.rodata @rom_v8, v8i32, addrspace 1, align 32
    .i32 1, 2, 3, 4, 5, 6, 7, 8
.enddata

.proc export @main () : i32, cc "c", nounwind
entry:
    %pr128 = addr @rom_i128
    %v128 = load.i128 %pr128, align 16
    %ok1 = cmp_eq.i128 %v128, 305419896
    %prv8 = addr @rom_v8
    %vv8 = load.v8i32 %prv8, align 32
    %e0 = extract.v8i32 %vv8, 0
    %e5 = extract.v8i32 %vv8, 5
    %e7 = extract.v8i32 %vv8, 7
    %s1 = add.i32 %e0, %e5
    %s2 = add.i32 %s1, %e7
    %ok2 = cmp_eq.i32 %s2, 15
    %slot128 = alloca i128, align 16
    %p2_128 = addrspacecast.ptr(2) %slot128
    %val_big = const.i128 1234567890123456789
    store.i128 %val_big, %p2_128, align 16
    %pi_wide = ptrtoint.i64 %p2_128
    %p2_rt = inttoptr.ptr(2) %pi_wide
    %ld_big = load.i128 %p2_rt, align 16
    %ok3 = cmp_eq.i128 %ld_big, %val_big
    %slotv8 = alloca v8i32, align 32
    %p2_v8 = addrspacecast.ptr(2) %slotv8
    store.v8i32 %vv8, %p2_v8, align 32
    %ld_v8 = load.v8i32 %p2_v8, align 32
    %re3 = extract.v8i32 %ld_v8, 3
    %re6 = extract.v8i32 %ld_v8, 6
    %rs = add.i32 %re3, %re6
    %ok4 = cmp_eq.i32 %rs, 11
    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %a1, %ok3
    %a3 = and.i8 %a2, %ok4
    %z = zext.i32 %a3
    %ret = sub.i32 1, %z
    ret %ret
.endproc
