// Regression tests for hare-pir pre-release fixes (C1, C2, H2, H3, H4, M4, M5).

type my_union = union {
	a: u32,
	b: u64,
};

type pair_arr = [3](int, int);

let defer_log: [4]int = [0...];
let defer_pos: size = 0;

fn push_log(v: int) void = {
	defer_log[defer_pos] = v;
	defer_pos += 1;
};

fn test_union_local() void = {
	let u = my_union { a = 0x12345678u32 };
	assert(u.a == 0x12345678u32);
	let u2 = my_union { b = 0x1122334455667788u64 };
	assert(u2.b == 0x1122334455667788u64);
};

fn test_for_unpack_ptr() void = {
	let arr: pair_arr = [(1, 10), (2, 20), (3, 30)];
	let p: *pair_arr = &arr;
	let sum = 0;
	for (let (a, b) .. p) {
		sum += a * 100 + b;
	};
	assert(sum == 660);
};

fn test_agg_self_assign() void = {
	let s = struct { x: i64 = 11, y: i64 = 22, z: i64 = 33 };
	s = s;
	assert(s.x == 11 && s.y == 22 && s.z == 33);
};

fn test_static_append_insert_oom() void = {
	let backing: [3]int = [10, 20, 0];
	let sl: []int = backing[..2];
	assert(len(sl) == 2);

	// Static append within capacity succeeds
	let r1 = static append(sl, 30);
	assert(r1 is void);
	assert(len(sl) == 3 && sl[2] == 30);

	// Static append past capacity must return nomem AND preserve len(sl) == 3!
	let r2 = static append(sl, 40);
	assert(r2 is nomem);
	assert(len(sl) == 3);
	assert(sl[0] == 10 && sl[1] == 20 && sl[2] == 30);

	// Static insert past capacity must return nomem AND preserve len(sl) == 3!
	let r3 = static insert(sl[1], 99);
	assert(r3 is nomem);
	assert(len(sl) == 3);
	assert(sl[0] == 10 && sl[1] == 20 && sl[2] == 30);
};

fn test_dynamic_append_grow() void = {
	let sl: []int = [];
	defer free(sl);
	for (let i = 0; i < 20; i += 1) {
		append(sl, i * 2)!;
	};
	assert(len(sl) == 20);
	assert(sl[0] == 0 && sl[19] == 38);
	// Self-append (tests aliasing + rt.ensure doubling)
	append(sl, sl...)!;
	assert(len(sl) == 40);
	assert(sl[20] == 0 && sl[39] == 38);
	insert(sl[1], 777)!;
	assert(len(sl) == 41 && sl[1] == 777 && sl[2] == 2);
};

fn test_early_term_subexpr(flag: bool) int = {
	let arr: [4]int = [1, 2, 3, 4];
	let s = arr[if (flag) return 11 else 1 .. if (flag) return 12 else 3];
	let p = if (flag) return 13 else &arr;
	let v = (*p)[if (flag) return 14 else 0];
	let dyn: []int = alloc([0...], if (flag) return 15 else 2z)!;
	defer free(dyn);
	return s[0] + v + (len(dyn): int);
};

fn test_nested_defer_helper() void = {
	defer {
		push_log(2);
		defer push_log(3);
		push_log(1);
	};
	push_log(0);
};

fn test_nested_defer() void = {
	defer_pos = 0;
	test_nested_defer_helper();
	assert(defer_pos == 4);
	assert(defer_log[0] == 0);
	assert(defer_log[1] == 2);
	assert(defer_log[2] == 1);
	assert(defer_log[3] == 3);
};

export fn main() void = {
	test_union_local();
	test_for_unpack_ptr();
	test_agg_self_assign();
	test_static_append_insert_oom();
	test_dynamic_append_grow();
	assert(test_early_term_subexpr(true) == 11);
	assert(test_early_term_subexpr(false) == 5);
	test_nested_defer();
};
