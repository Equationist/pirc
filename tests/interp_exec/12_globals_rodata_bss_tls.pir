; MODE: LIR
; EXPECT_RET: 53
.target "x86_64-unknown-linux-gnu"

.rodata @greeting, align 1
    .bytes "PIR!", 0
.enddata
.data @g_counter, i32, align 4
    .i32 20
.enddata
.data @g_bss, i64, align 8
    .zero
.enddata
.tls @t_accum, i32, align 4
    .i32 7
.enddata
.rodata @g_nums, align 4
    .bytes 10, 0, 0, 0, 26, 0, 0, 0
.enddata
.rodata @g_second_ptr, align 8
    .ptr @g_nums + 4
.enddata

.proc export @main () : i32, cc "c", nounwind
entry:
    %gp = addr @greeting
    %ch = load.i8 %gp, align 1
    %c_ok = cmp_eq.i8 %ch, 80
    %bp = addr @g_bss
    %b0 = load.i64 %bp, align 8
    %b_ok = cmp_eq.i64 %b0, 0
    %ok = and.i8 %c_ok, %b_ok
    br %ok, update, fail
update:
    %cp = addr @g_counter
    %cv = load.i32 %cp, align 4
    %cv1 = add.i32 %cv, 5
    store.i32 %cv1, %cp, align 4
    %tp = addr @t_accum
    %tv = load.i32 %tp, align 4
    %tv1 = add.i32 %tv, 2
    store.i32 %tv1, %tp, align 4
    %sp = addr @g_second_ptr
    %target_p = load.ptr %sp, align 8
    %num2 = load.i32 %target_p, align 4
    %cv2 = load.i32 %cp, align 4
    %tv2 = load.i32 %tp, align 4
    %s1 = add.i32 %cv2, %tv2
    %s2 = add.i32 %s1, %num2
    %res = sub.i32 %s2, 7
    ret %res
fail:
    trap
.endproc
