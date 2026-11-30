// EXPECT_RET: 0
// V1-M1 executable test: null, lossless float bit literals, typed braced data,
// rel32, hidden linkage, alias (func & global), interleaved decls, matching
// extern+definition coexistence (before and after), cold/inline/noinline,
// and direct call signature override `call @fn : @Sig(...)`.

target "x86_64-unknown-linux-gnu"

// Forward externs before definitions
extern func @inc(%x: i32) -> i32 cc "internal" nounwind
extern @g_base = global i32

sig @IncSig = (i32) -> i32 cc "internal"

// Hidden read-only global + regular read-only global for rel32 portability across ELF/Mach-O/COFF
hidden @ro_a = data i32 = 111, align 4
@ro_b = data i32 = 222, align 4

@rel_tab = data align 4 {
    rel32 @ro_a - @rel_tab,
    rel32 @ro_b - @rel_tab
}

@typed_blob = data align 8 {
    i8 7,
    i8 -3,
    i16 1025,
    i32 -123456,
    i64 9876543210,
    f32:0x7fc00042,
    f32:0x80000000,
    f64:0x7ff8000000001234,
    null,
    ptr @g_base
}

@g_base = global i32 = 41, align 4
// Matching extern after definition
extern @g_base = global i32

@g_base_alias = alias @g_base
@inc_alias = alias @inc

func @inc(%x: i32) -> i32 cc "internal" nounwind noinline {
.entry:
    %r = add.i32 %x, 1
    ret %r
}
// Matching extern after definition
extern func @inc(%x: i32) -> i32 cc "internal" nounwind

hidden func @add_inline(%a: i32, %b: i32) -> i32 cc "internal" inline nounwind {
.entry:
    %r = add.i32 %a, %b
    ret %r
}

func @fail_cold(%code: i32) -> i32 cc "internal" cold noinline nounwind {
.entry:
    ret %code
}

export func @main() -> i32 cc "c" {
.entry:
    // 1. null literal checks
    %p0 = const.ptr null
    %eq0 = cmp_eq.ptr %p0, null
    br %eq0, .chk_float, .bad(1)

.chk_float:
    // 2. Lossless float bit literals (custom NaN payload & -0.0)
    %nan32 = const.f32 f32:0x7fc00042
    %b32 = bitcast.i32 %nan32
    %ok_n32 = cmp_eq.i32 %b32, 0x7fc00042
    br %ok_n32, .chk_f64, .bad(2)

.chk_f64:
    %nan64 = const.f64 f64:0x7ff8000000001234
    %b64 = bitcast.i64 %nan64
    %ok_n64 = cmp_eq.i64 %b64, 0x7ff8000000001234
    br %ok_n64, .chk_negz, .bad(3)

.chk_negz:
    %nz32 = const.f32 f32:0x80000000
    %bnz32 = bitcast.i32 %nz32
    %ok_nz = cmp_eq.i32 %bnz32, -2147483648
    br %ok_nz, .chk_blob, .bad(4)

.chk_blob:
    // 3. Typed braced data layout check:
    // off 0: i8 7, off 1: i8 -3, off 2: i16 1025, off 4: i32 -123456,
    // off 8: i64 9876543210, off 16: f32:0x7fc00042, off 20: f32:0x80000000,
    // off 24: f64:0x7ff8000000001234, off 32: null ptr, off 32+ptr: ptr @g_base
    %tb = addr @typed_blob
    %v_i8 = load.i8 %tb, align 1
    %ok_b0 = cmp_eq.i8 %v_i8, 7
    br %ok_b0, .chk_b1, .bad(5)

.chk_b1:
    %p_i8b = ptr_add.i32 %tb, 1
    %v_i8b = load.i8 %p_i8b, align 1
    %ok_b1 = cmp_eq.i8 %v_i8b, -3
    br %ok_b1, .chk_b2, .bad(6)

.chk_b2:
    %p_i16 = ptr_add.i32 %tb, 2
    %v_i16 = load.i16 %p_i16, align 2
    %ok_b2 = cmp_eq.i16 %v_i16, 1025
    br %ok_b2, .chk_b3, .bad(7)

.chk_b3:
    %p_i32 = ptr_add.i32 %tb, 4
    %v_i32 = load.i32 %p_i32, align 4
    %ok_b3 = cmp_eq.i32 %v_i32, -123456
    br %ok_b3, .chk_b4, .bad(8)

.chk_b4:
    %p_i64 = ptr_add.i32 %tb, 8
    %v_i64 = load.i64 %p_i64, align 8
    %ok_b4 = cmp_eq.i64 %v_i64, 9876543210
    br %ok_b4, .chk_b5, .bad(9)

.chk_b5:
    %p_f32 = ptr_add.i32 %tb, 16
    %v_f32b = load.i32 %p_f32, align 4
    %ok_b5 = cmp_eq.i32 %v_f32b, 0x7fc00042
    br %ok_b5, .chk_b6, .bad(10)

.chk_b6:
    %p_f64 = ptr_add.i32 %tb, 24
    %v_f64b = load.i64 %p_f64, align 8
    %ok_b6 = cmp_eq.i64 %v_f64b, 0x7ff8000000001234
    br %ok_b6, .chk_b7, .bad(11)

.chk_b7:
    %p_null = ptr_add.i32 %tb, 32
    %v_null = load.ptr %p_null, align 1
    %ok_b7 = cmp_eq.ptr %v_null, null
    br %ok_b7, .chk_alias, .bad(12)

.chk_alias:
    // 4. Global alias + function alias + call : @Sig override + hidden inline fn
    %ga = addr @g_base_alias
    %gv = load.i32 %ga, align 4
    %c1 = call @inc : @IncSig(%gv)
    %c2 = call @inc_alias(%c1)
    %c3 = call @add_inline(%c2, 10)
    // 41 -> 42 -> 43 -> 53
    %ok_al = cmp_eq.i32 %c3, 53
    br %ok_al, .chk_rel32, .bad(13)

.chk_rel32:
    // 5. rel32 @ro_a - @rel_tab and rel32 @ro_b - @rel_tab
    %rt = addr @rel_tab
    %rt_i = ptrtoint.i64 %rt
    %off_a32 = load.i32 %rt, align 4
    %off_a64 = sext.i64 %off_a32
    %pa_i = add.i64 %rt_i, %off_a64
    %pa = inttoptr.ptr %pa_i
    %va = load.i32 %pa, align 4
    %ok_ra = cmp_eq.i32 %va, 111
    br %ok_ra, .chk_rel32b, .bad(14)

.chk_rel32b:
    %rt4 = ptr_add.i32 %rt, 4
    %off_b32 = load.i32 %rt4, align 4
    %off_b64 = sext.i64 %off_b32
    %pb_i = add.i64 %rt_i, %off_b64
    %pb = inttoptr.ptr %pb_i
    %vb = load.i32 %pb, align 4
    %ok_rb = cmp_eq.i32 %vb, 222
    br %ok_rb, .done, .bad(15)

.done:
    ret 0

.bad(%code: i32):
    %r = call @fail_cold(%code)
    ret %r
}
