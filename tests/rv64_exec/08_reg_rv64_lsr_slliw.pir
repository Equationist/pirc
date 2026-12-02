target "riscv64-unknown-elf"

// Regression test: RV64 LSR must not peel 32-bit slliw/addw/mulw as 64-bit linear recurrences.
func @lsr_slliw_wrap(%buf: ptr, %inv_off: i32, %n: i32) -> i32 noinline nounwind {
.entry:
    %ok = cmp_gt_s.i32 %n, 0
    br %ok, .pre, .empty

.pre:
    jmp .loop(0, 0)

.loop(%i: i32, %sum: i32):
    %idx = add.i32 %inv_off, %i [wrap]
    %off32 = shl.i32 %idx, 2 [mask]
    %off64 = sext.i64 %off32
    %p = ptr_add.i64 %buf, %off64
    %v = load.i32 %p, align 4
    %sum2 = add.i32 %sum, %v [wrap]
    %i2 = add.i32 %i, 1 [wrap]
    %c = cmp_lt_s.i32 %i2, %n
    br %c, .loop(%i2, %sum2), .done(%sum2)

.done(%res: i32):
    ret %res

.empty:
    ret 0
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %buf = alloca [4 x i32]
    %p0 = ptr_add.i64 %buf, 0
    %p1 = ptr_add.i64 %buf, 4
    %p2 = ptr_add.i64 %buf, 8
    %p3 = ptr_add.i64 %buf, 12
    store.i32 10, %p0, align 4
    store.i32 20, %p1, align 4
    store.i32 30, %p2, align 4
    store.i32 40, %p3, align 4
    %r = call @lsr_slliw_wrap(%buf, 1073741824, 4)
    %ok = cmp_eq.i32 %r, 100
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
