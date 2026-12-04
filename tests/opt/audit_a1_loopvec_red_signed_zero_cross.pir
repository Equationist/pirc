// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_LIR_CONTAINS: load.v4i32
// Regression test: signed zero-crossing reduction (-16..16) and inclusive <= reduction.

target "aarch64-apple-darwin"

extern func @malloc(%sz: i64) -> ptr cc "c" nounwind
extern func @free(%p: ptr) -> void cc "c" nounwind

func @sum_signed_cross(%mid: ptr noalias, %lo: i64, %hi: i64) -> i32 cc "c" noinline {
.entry:
    jmp .hdr(%lo, 0)

.hdr(%i: i64, %acc: i32):
    %ok = cmp_lt_s.i64 %i, %hi
    br %ok, .body, .exit

.body:
    %off = shl.i64 %i, 2 [mask]
    %p = ptr_add.i64 %mid, %off
    %v = load.i32 %p, align 4
    %acc1 = add.i32 %acc, %v [unsafe_s]
    %i1 = add.i64 %i, 1 [wrap]
    jmp .hdr(%i1, %acc1)

.exit:
    ret %acc
}

func @sum_inclusive_i32(%mid: ptr noalias, %lo: i32, %hi: i32) -> i32 cc "c" noinline {
.entry:
    jmp .hdr(%lo, 0)

.hdr(%i: i32, %acc: i32):
    %ok = cmp_le_s.i32 %i, %hi
    br %ok, .body, .exit

.body:
    %i64 = sext.i64 %i
    %off = shl.i64 %i64, 2 [mask]
    %p = ptr_add.i64 %mid, %off
    %v = load.i32 %p, align 4
    %acc1 = add.i32 %acc, %v [wrap]
    %i1 = add.i32 %i, 1 [wrap]
    jmp .hdr(%i1, %acc1)

.exit:
    ret %acc
}

export func @main() -> i32 cc "c" {
.entry:
    %buf = call @malloc(256)
    jmp .init(0)

.init(%k: i64):
    %done = cmp_ge_s.i64 %k, 40
    br %done, .run, .init_b

.init_b:
    %off = shl.i64 %k, 2 [mask]
    %p = ptr_add.i64 %buf, %off
    %kv = trunc.i32 %k
    %val = add.i32 %kv, 1 [wrap]
    store.i32 %val, %p, align 4
    %k1 = add.i64 %k, 1 [wrap]
    jmp .init(%k1)

.run:
    // mid points to buf[20], so indices -16..15 access buf[4..35] -> values 5..36
    // sum(5..36) = 32 * (5 + 36) / 2 = 656
    %mid = ptr_add.i64 %buf, 80
    %s1 = call @sum_signed_cross(%mid, -16, 16)
    // inclusive -16..15 -> same 32 elements -> 656
    %s2 = call @sum_inclusive_i32(%mid, -16, 15)
    call @free(%buf)
    %ok1 = cmp_eq.i32 %s1, 656
    %ok2 = cmp_eq.i32 %s2, 656
    %ok = and.i8 %ok1, %ok2
    %res = select.i32 %ok, 0, 1
    ret %res
}
