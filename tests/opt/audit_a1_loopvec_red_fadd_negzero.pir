// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_LIR_CONTAINS: load.v4f32
// Regression test: fadd [fast] reduction must initialize accumulators to -0.0 so -0.0 + -0.0 == -0.0.

target "aarch64-apple-darwin"

extern func @malloc(%sz: i64) -> ptr cc "c" nounwind
extern func @free(%p: ptr) -> void cc "c" nounwind

func @sum_f32_fast(%arr: ptr noalias, %n: i64, %init: f32) -> f32 cc "c" noinline {
.entry:
    jmp .hdr(0, %init)

.hdr(%i: i64, %acc: f32):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, .body, .exit

.body:
    %off = shl.i64 %i, 2 [mask]
    %p = ptr_add.i64 %arr, %off
    %v = load.f32 %p, align 4
    %acc1 = fadd.f32 %acc, %v [fast]
    %i1 = add.i64 %i, 1 [wrap]
    jmp .hdr(%i1, %acc1)

.exit:
    ret %acc
}

export func @main() -> i32 cc "c" {
.entry:
    %buf = call @malloc(64)
    %nz_bits = const.i32 -2147483648
    %nz = bitcast.f32 %nz_bits
    jmp .init(0)

.init(%k: i64):
    %done = cmp_ge_s.i64 %k, 16
    br %done, .run, .init_b

.init_b:
    %off = shl.i64 %k, 2 [mask]
    %p = ptr_add.i64 %buf, %off
    store.f32 %nz, %p, align 4
    %k1 = add.i64 %k, 1 [wrap]
    jmp .init(%k1)

.run:
    %s = call @sum_f32_fast(%buf, 16, %nz)
    call @free(%buf)
    %bits = bitcast.i32 %s
    %ok = cmp_eq.i32 %bits, -2147483648
    %res = select.i32 %ok, 0, 1
    ret %res
}
