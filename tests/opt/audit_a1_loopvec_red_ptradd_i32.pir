// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_LIR_FORBIDS: load.v4i32
// Regression test: reduction loop using ptr_add.i32 must NOT be vectorized.

target "aarch64-apple-darwin"

extern func @malloc(%sz: i64) -> ptr cc "c" nounwind
extern func @free(%p: ptr) -> void cc "c" nounwind

func @sum_ptradd_i32(%arr: ptr noalias, %n: i32) -> i32 cc "c" noinline {
.entry:
    jmp .hdr(0, 0)

.hdr(%i: i32, %acc: i32):
    %ok = cmp_lt_s.i32 %i, %n
    br %ok, .body, .exit

.body:
    %off = shl.i32 %i, 2 [mask]
    %p = ptr_add.i32 %arr, %off
    %v = load.i32 %p, align 4
    %acc1 = add.i32 %acc, %v [wrap]
    %i1 = add.i32 %i, 1 [wrap]
    jmp .hdr(%i1, %acc1)

.exit:
    ret %acc
}

export func @main() -> i32 cc "c" {
.entry:
    %buf = call @malloc(64)
    jmp .init(0)

.init(%k: i32):
    %done = cmp_ge_s.i32 %k, 16
    br %done, .run, .init_b

.init_b:
    %off = shl.i32 %k, 2 [mask]
    %p = ptr_add.i32 %buf, %off
    store.i32 %k, %p, align 4
    %k1 = add.i32 %k, 1 [wrap]
    jmp .init(%k1)

.run:
    %s = call @sum_ptradd_i32(%buf, 16)
    call @free(%buf)
    %ok = cmp_eq.i32 %s, 120
    %res = select.i32 %ok, 0, 1
    ret %res
}
