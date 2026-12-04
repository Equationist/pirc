// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause
//
// Regression tests for Track A5a fixes in hare-pir.

type pair = struct {
	a: u64,
	b: u64,
};

type big_tu = (int | pair | str);

fn make_pair(a: u64, b: u64) big_tu = pair { a = a, b = b };

fn test_tagged_union_and_switch() void = {
	const u1 = make_pair(0x1122334455667788u64, 0x99AABBCCDDEEFF00u64);
	match (u1) {
	case let s: pair =>
		assert(s.a == 0x1122334455667788u64);
		assert(s.b == 0x99AABBCCDDEEFF00u64);
	case =>
		abort("expected pair");
	};

	const u2: big_tu = 42;
	match (u2) {
	case let n: int =>
		assert(n == 42);
	case =>
		abort("expected int");
	};

	let sw_int = switch (3) {
	case 1 => yield 10;
	case 2 => yield 20;
	case => yield 99;
	};
	assert(sw_int == 99);

	let sw_str = switch ("baz") {
	case "foo" => yield 1;
	case "bar" => yield 2;
	case => yield 77;
	};
	assert(sw_str == 77);

	// Float/Int casts exercising ensure_ssa_val with immediates and SSA values
	let f64v: f64 = 3.5f32: f64;
	let f32v: f32 = f64v: f32;
	let iv: int = 12.75f64: int;
	let fv: f64 = 42i32: f64;
	assert(f32v == 3.5f32);
	assert(iv == 12);
	assert(fv == 42.0);
};

fn passthrough_valist(ap: valist) valist = {
	return ap;
};

fn sum_via_returned_valist(n: int, ...) int = {
	let ap = vastart();
	let ap2 = passthrough_valist(ap);
	let total: int = 0;
	for (let i = 0; i < n; i += 1) {
		total += vaarg(ap2, int);
	};
	vaend(ap2);
	vaend(ap);
	return total;
};

@test fn sample_test() void = {
	assert(1 + 1 == 2);
};

export fn main() void = {
	test_tagged_union_and_switch();
	assert(sum_via_returned_valist(3, 10, 20, 12) == 42);
};
