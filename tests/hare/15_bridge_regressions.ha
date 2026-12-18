// Regression tests for hare-pir bridge fixes:
// 1. Unaligned loads/stores on str, slices, and tagged unions inside @packed structs
// 2. Diverging (`never`) subexpressions inside struct/tuple/array/slice/union/unpack/cast/append
// 3. `for (let x: T .. list)` and `for (let x: T => iter())` with widened/union/slice types
// 4. `alloc` slice byte-size multiplication overflow returning `nomem`
// 5. `static let` inside `defer` with multiple exit paths
// 6. `@symbol("malloc"|"realloc"|"free"|"memcmp")` under `--interp` (no duplicate externs)
// 7. Subset matching (`is`/`as`/`match`) of a tagged union inside nested aliased tagged unions
// 8. `ptrtoint` on immediate `null` and nullable pointer to tagged union matching `null`

@symbol("malloc") fn c_malloc(n: size) nullable *opaque;
@symbol("realloc") fn c_realloc(p: nullable *opaque, n: size) nullable *opaque;
@symbol("free") fn c_free(p: nullable *opaque) void;
@symbol("memcmp") fn c_memcmp(a: *const opaque, b: *const opaque, n: size) int;
@symbol("abort") fn c_abort() never;

// ---- 1. @packed struct with str, slice, and tagged union ----

type packed_tu = (int | str | bool);

type packed_box = struct @packed {
	pad: u8,
	s: str,
	pad2: u8,
	sl: []int,
	pad3: u8,
	u: packed_tu,
	pad4: u8,
	opt_ptr: (*int | nomem),
};

fn test_packed_aggregates() void = {
	let p = packed_box {
		pad = 0x5Au8,
		s = "hello",
		pad2 = 0xA5u8,
		sl = alloc([10, 20, 30])!,
		pad3 = 0x3Cu8,
		u = 42,
		pad4 = 0xC3u8,
		opt_ptr = alloc(99),
	};
	defer free(p.sl);

	assert(p.pad == 0x5Au8);
	assert(p.pad2 == 0xA5u8);
	assert(p.pad3 == 0x3Cu8);
	assert(p.pad4 == 0xC3u8);

	// str inside @packed struct
	assert(len(p.s) == 5);
	assert(p.s == "hello");
	assert(p.s != "world");
	p.s = "hare-pir";
	assert(len(p.s) == 8);
	assert(p.s == "hare-pir");

	// slice append / insert / delete (including rt.unensure staging) inside @packed struct
	assert(len(p.sl) == 3);
	append(p.sl, 40)!;
	append(p.sl, [50, 60]...)!;
	insert(p.sl[1], 15)!;
	assert(len(p.sl) == 7);
	assert(p.sl[0] == 10 && p.sl[1] == 15 && p.sl[2] == 20 && p.sl[6] == 60);
	delete(p.sl[1]);
	assert(len(p.sl) == 6 && p.sl[1] == 20);
	delete(p.sl[2..6]);
	assert(len(p.sl) == 2 && p.sl[0] == 10 && p.sl[1] == 20);

	// tagged union inside @packed struct
	assert(p.u is int);
	assert(p.u as int == 42);
	p.u = "packed-str";
	assert(p.u is str);
	assert(p.u as str == "packed-str");
	p.u = true;
	let matched = match (p.u) {
	case let b: bool =>
		yield if (b) 7 else 0;
	case =>
		yield -1;
	};
	assert(matched == 7);

	// alloc object into @packed struct tagged-union field
	assert(p.opt_ptr is *int);
	let ip = p.opt_ptr as *int;
	assert(*ip == 99);
	free(ip);
};

// ---- 2. `never` subexpressions inside composite literals, unpack, cast, append ----

type pair_struct = struct {
	z: void,
	a: int,
	b: int,
};

type u_ab = union {
	a: int,
	b: f64,
};

fn diverge_in_struct(flag: bool) int = {
	if (flag) {
		let _ = pair_struct {
			z = void,
			a = return 11,
			b = 22,
		};
	};
	if (!flag) {
		let _ = pair_struct {
			z = return 12,
			a = 1,
			b = 2,
		};
	};
	return 0;
};

fn diverge_in_tuple_and_unpack(mode: int) int = {
	if (mode == 0) {
		let _: (int, int) = (return 21, 99);
	};
	if (mode == 1) {
		let _: (int, int) = (1, return 22);
	};
	if (mode == 2) {
		let (x, y): (int, int) = return 23;
		return x + y;
	};
	return 0;
};

fn diverge_in_array_cast_union(mode: int) int = {
	if (mode == 0) {
		let _: [3]int = [return 31, 2, 3];
	};
	if (mode == 1) {
		let _: [4]int = [return 32, 2...];
	};
	if (mode == 2) {
		let _ = u_ab { a = return 33 };
	};
	if (mode == 3) {
		let s: []int = alloc([1, 2])!;
		defer free(s);
		append(s, [return 34, 5]...)!;
	};
	if (mode == 4) {
		let s: []int = alloc([1, 2])!;
		defer free(s);
		append(s, [return 35...], 4)!;
	};
	if (mode == 5) {
		let _: []int = [return 36, 2];
	};
	return 0;
};

fn test_never_subexprs() void = {
	assert(diverge_in_struct(true) == 11);
	assert(diverge_in_struct(false) == 12);
	assert(diverge_in_tuple_and_unpack(0) == 21);
	assert(diverge_in_tuple_and_unpack(1) == 22);
	assert(diverge_in_tuple_and_unpack(2) == 23);
	assert(diverge_in_array_cast_union(0) == 31);
	assert(diverge_in_array_cast_union(1) == 32);
	assert(diverge_in_array_cast_union(2) == 33);
	assert(diverge_in_array_cast_union(3) == 34);
	assert(diverge_in_array_cast_union(4) == 35);
	assert(diverge_in_array_cast_union(5) == 36);
};

// ---- 3. `for` with explicit assignable wider / union / slice binding types ----

let g_i16_idx: size = 0;
let g_i16_vals: [3]i16 = [-10i16, 0i16, 300i16];

fn next_i16() (i16 | done) = {
	if (g_i16_idx >= len(g_i16_vals)) {
		return done;
	};
	let v = g_i16_vals[g_i16_idx];
	g_i16_idx += 1;
	return v;
};

let g_f32_idx: size = 0;
let g_f32_vals: [2]f32 = [1.5f32, -2.25f32];

fn next_f32() (f32 | done) = {
	if (g_f32_idx >= len(g_f32_vals)) {
		return done;
	};
	let v = g_f32_vals[g_f32_idx];
	g_f32_idx += 1;
	return v;
};

let g_multi_idx: size = 0;

fn next_multi() (int | str | done) = {
	let i = g_multi_idx;
	g_multi_idx += 1;
	if (i == 0) return 100;
	if (i == 1) return "ok";
	if (i == 2) return 23;
	return done;
};

type for_inner_u = (int | str);
type for_outer_u = (for_inner_u | f64);

fn test_for_assignable_types() void = {
	// FOR_EACH_VALUE: signed widening i8 -> i64
	let s8: [3]i8 = [-5i8, 0i8, 127i8];
	let sum_i64: i64 = 0;
	for (let x: i64 .. s8) {
		sum_i64 += x;
	};
	assert(sum_i64 == 122i64);

	// FOR_EACH_VALUE: unsigned widening u8 -> u64
	let u8s: [2]u8 = [200u8, 55u8];
	let sum_u64: u64 = 0;
	for (let x: u64 .. u8s) {
		sum_u64 += x;
	};
	assert(sum_u64 == 255u64);

	// FOR_EACH_VALUE: float widening f32 -> f64
	let f32s: [2]f32 = [1.5f32, 2.25f32];
	let sum_f64: f64 = 0.0;
	for (let x: f64 .. f32s) {
		sum_f64 += x;
	};
	assert(sum_f64 == 3.75);

	// FOR_EACH_VALUE: wrapping into tagged union (with int widening i16 -> i64)
	let i16s: [2]i16 = [-7i16, 17i16];
	let u_sum: i64 = 0;
	for (let x: (i64 | str) .. i16s) {
		assert(x is i64);
		u_sum += x as i64;
	};
	assert(u_sum == 10i64);

	// FOR_EACH_VALUE: array element -> slice
	let mat: [2][2]int = [[1, 2], [3, 4]];
	let mat_sum: int = 0;
	for (let row: []int .. mat) {
		assert(len(row) == 2);
		mat_sum += row[0] + row[1];
	};
	assert(mat_sum == 10);

	// FOR_EACH_ITERATOR: signed widening i16 -> i64
	g_i16_idx = 0;
	let it_sum: i64 = 0;
	for (let x: i64 => next_i16()) {
		it_sum += x;
	};
	assert(it_sum == 290i64);

	// FOR_EACH_ITERATOR: float widening f32 -> f64
	g_f32_idx = 0;
	let it_fsum: f64 = 0.0;
	for (let x: f64 => next_f32()) {
		it_fsum += x;
	};
	assert(it_fsum == -0.75);

	// FOR_EACH_ITERATOR: widening + tagged union wrapping
	g_i16_idx = 0;
	let it_usum: i64 = 0;
	for (let x: (i64 | str) => next_i16()) {
		assert(x is i64);
		it_usum += x as i64;
	};
	assert(it_usum == 290i64);

	// FOR_EACH_ITERATOR: multi-variant iterator into superset tagged union
	g_multi_idx = 0;
	let m_ints: int = 0;
	let m_strs: int = 0;
	for (let x: (int | str | f64) => next_multi()) {
		match (x) {
		case let n: int => m_ints += n;
		case let s: str => { assert(s == "ok"); m_strs += 1; };
		case f64 => abort("unexpected f64");
		};
	};
	assert(m_ints == 123 && m_strs == 1);

	// FOR_EACH_ITERATOR: multi-variant iterator into nested aliased tagged union
	g_multi_idx = 0;
	let n_ints: int = 0;
	let n_strs: int = 0;
	for (let x: for_outer_u => next_multi()) {
		match (x) {
		case let inner: for_inner_u =>
			match (inner) {
			case let n: int => n_ints += n;
			case let s: str => { assert(s == "ok"); n_strs += 1; };
			};
		case f64 => abort("unexpected f64");
		};
	};
	assert(n_ints == 123 && n_strs == 1);
};

// ---- 4. `alloc` slice byte-size multiplication overflow -> `nomem` ----

fn test_alloc_mul_overflow() void = {
	// huge * sizeof(i64) = (2^61 + 1) * 8 wraps modulo 2^64 to 8!
	// Must detect overflow and return `nomem` instead of allocating 8 bytes.
	let huge: size = 0x2000000000000001z;
	let r1: ([]i64 | nomem) = alloc([0i64...], huge);
	match (r1) {
	case nomem => void;
	case let s: []i64 => {
		free(s);
		abort("alloc len overflow must return nomem");
	};
	};

	let empty: []i64 = [];
	let r2: ([]i64 | nomem) = alloc(empty, huge);
	match (r2) {
	case nomem => void;
	case let s: []i64 => {
		free(s);
		abort("alloc cap overflow must return nomem");
	};
	};
};

// ---- 5. `static let` inside `defer` with multiple exit paths ----

let g_defer_last: int = 0;

fn defer_static_helper(early: bool) int = {
	defer {
		static let counter: int = 0;
		counter += 1;
		g_defer_last = counter;
	};
	if (early) {
		return 1;
	};
	return 2;
};

fn test_static_in_defer() void = {
	assert(defer_static_helper(true) == 1);
	assert(g_defer_last == 1);
	assert(defer_static_helper(false) == 2);
	assert(g_defer_last == 2);
	assert(defer_static_helper(true) == 1);
	assert(g_defer_last == 3);
};

// ---- 6. `@symbol("malloc"|"realloc"|"free"|"memcmp")` under `--interp` ----

fn test_libc_extern_symbols() void = {
	let p = c_malloc(16);
	assert(p != null);
	let bp = p: *[*]u8;
	bp[0] = 0x41u8;
	bp[1] = 0x42u8;
	bp[2] = 0x43u8;

	let p2 = c_realloc(p, 32);
	assert(p2 != null);
	let bp2 = p2: *[*]u8;
	assert(bp2[0] == 0x41u8 && bp2[1] == 0x42u8 && bp2[2] == 0x43u8);

	let ref_bytes: [3]u8 = [0x41u8, 0x42u8, 0x43u8];
	assert(c_memcmp(p2: *const opaque, &ref_bytes: *const opaque, 3) == 0);
	c_free(p2);

	// Reference `@symbol("abort")` so `.proc extern @abort` is emitted & deduplicated under --interp
	if (p2 == null) {
		c_abort();
	};
};

// ---- 7. Subset matching inside nested aliased tagged unions ----

type inner_tu = (int | str | bool);
type outer_tu = (inner_tu | f64);
type deep_tu = (outer_tu | u8);

fn classify_outer(x: outer_tu) int = {
	return match (x) {
	case let sub: (int | str) =>
		yield match (sub) {
		case let n: int => yield n;
		case let s: str => yield len(s): int;
		};
	case let b: bool =>
		yield if (b) 1000 else 2000;
	case let d: f64 =>
		yield (d: int) + 3000;
	};
};

fn test_nested_subset_match() void = {
	let a: outer_tu = 42;
	let b: outer_tu = "hello";
	let c: outer_tu = true;
	let d: outer_tu = 5.0;

	assert(a is (int | str));
	assert(b is (int | str));
	assert(!(c is (int | str)));
	assert(!(d is (int | str)));

	let a_sub = a as (int | str);
	assert(a_sub is int && a_sub as int == 42);
	let b_sub = b as (int | str);
	assert(b_sub is str && b_sub as str == "hello");

	assert(classify_outer(a) == 42);
	assert(classify_outer(b) == 5);
	assert(classify_outer(c) == 1000);
	assert(classify_outer(d) == 3005);

	// Two levels deep: deep_tu -> outer_tu -> inner_tu -> subset (int | str)
	let d1: deep_tu = 77;
	let d2: deep_tu = "abc";
	let d3: deep_tu = false;
	let d4: deep_tu = 9u8;
	assert(d1 is (int | str));
	assert(d2 is (int | str));
	assert(!(d3 is (int | str)));
	assert(!(d4 is (int | str)));
	assert((d1 as (int | str)) as int == 77);
	assert((d2 as (int | str)) as str == "abc");

	// Nullable pointer to tagged union matching `null` & non-null (no UB on STORAGE_NULL)
	let np: nullable *outer_tu = null;
	assert(np is null);
	assert(!(np is *int));
	let np_nonnull: nullable *outer_tu = &a;
	assert(!(np_nonnull is null));
	assert(np_nonnull is *int);
	assert(*(np_nonnull as *int) == 42);
};

// ---- 8. `ptrtoint` on immediate `null` ----

fn test_ptrtoint_null() void = {
	let z: uintptr = (null: nullable *int): uintptr;
	assert(z == 0: uintptr);
};

export fn main() void = {
	test_packed_aggregates();
	test_never_subexprs();
	test_for_assignable_types();
	test_alloc_mul_overflow();
	test_static_in_defer();
	test_libc_extern_symbols();
	test_nested_subset_match();
	test_ptrtoint_null();
};
