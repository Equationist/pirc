// MODE: LIR
// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_LIR_CONTAINS: load.v4i32
// EXPECT_LIR_CONTAINS: store.v4i32
// EXPECT_LIR_CONTAINS: load.v2i64
// EXPECT_LIR_CONTAINS: store.v2i64
// EXPECT_LIR_CONTAINS: align 4
// Regression (B2): loop_vec must clamp widened 16-byte vector load/store
// alignment to scalar element alignment (never overstating alignment via
// orig.align == 0 or orig.align > elem_bytes), while preserving smaller align.

target "aarch64-apple-darwin"

extern func @malloc(%sz: i64) -> ptr cc "c" nounwind
extern func @free(%p: ptr) -> void cc "c" nounwind

// Scalar align 16 on i32 must be clamped to align 4 on widened load.v4i32/store.v4i32.
func @vec_add_overalign(%dst: ptr noalias, %src: ptr noalias, %n: i64) -> void noinline cc "c" nounwind {
.entry:
    jmp .cond(0)

.cond(%i: i64):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, .body, .exit

.body:
    %off = shl.i64 %i, 2 [mask]
    %sp = ptr_add.i64 %src, %off
    %v = load.i32 %sp, align 16
    %v2 = add.i32 %v, 7 [wrap]
    %dp = ptr_add.i64 %dst, %off
    store.i32 %v2, %dp, align 16
    %i1 = add.i64 %i, 1 [wrap]
    jmp .cond(%i1)

.exit:
    ret
}

// Scalar align 8 on i64 with 8-byte-aligned (non-16-byte-aligned) base pointers.
func @vec_add_i64_off8(%dst: ptr noalias, %src: ptr noalias, %n: i64) -> void noinline cc "c" nounwind {
.entry:
    jmp .cond(0)

.cond(%i: i64):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, .body, .exit

.body:
    %off = shl.i64 %i, 3 [mask]
    %sp = ptr_add.i64 %src, %off
    %v = load.i64 %sp, align 8
    %v2 = add.i64 %v, 5 [wrap]
    %dp = ptr_add.i64 %dst, %off
    store.i64 %v2, %dp, align 8
    %i1 = add.i64 %i, 1 [wrap]
    jmp .cond(%i1)

.exit:
    ret
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %src = call @malloc(256)
    %dst = call @malloc(256)
    // Pass 8-byte-aligned (NOT 16-byte-aligned) pointers into vec_add_i64_off8.
    %src8 = ptr_add.i64 %src, 8
    %dst8 = ptr_add.i64 %dst, 8
    jmp .init(0)

.init(%k: i64):
    %done = cmp_ge_s.i64 %k, 16
    br %done, .run, .init_b

.init_b:
    %off = shl.i64 %k, 3 [mask]
    %p = ptr_add.i64 %src8, %off
    store.i64 %k, %p, align 8
    %k1 = add.i64 %k, 1 [wrap]
    jmp .init(%k1)

.run:
    call @vec_add_overalign(%dst, %src, 0)
    call @vec_add_i64_off8(%dst8, %src8, 16)
    %d0 = load.i64 %dst8, align 8
    %p15 = ptr_add.i64 %dst8, 120
    %d15 = load.i64 %p15, align 8
    %c0 = cmp_eq.i64 %d0, 5
    %c15 = cmp_eq.i64 %d15, 20
    %ok = and.i8 %c0, %c15
    call @free(%src)
    call @free(%dst)
    %ret = select.i32 %ok, 0, 1
    ret %ret
}
