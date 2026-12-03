// Regression tests for Track A3 hare-pir fixes (interp + native compatible).

def SUBSLICE_NONZERO: []int = [10, 20, 30, 40][2..4];
def SUBSLICE_ZERO_LEN: []int = [10, 20, 30][1..1];
let GLOBAL_ZERO_LEN: []int = [10, 20, 30][1..1];

type inner_tu = (u8 | u64);

let iter_step: int = 0;

fn next_inner() (inner_tu | done) = {
	iter_step += 1;
	if (iter_step == 1) {
		return 5u8: inner_tu;
	} else if (iter_step == 2) {
		return 1000000000000u64: inner_tu;
	};
	return done;
};

let sub_step: int = 0;

fn next_subset() (u8 | u16 | done) = {
	sub_step += 1;
	if (sub_step == 1) {
		return 7u8;
	} else if (sub_step == 2) {
		return 500u16;
	};
	return done;
};

let tick_count: int = 0;

fn tick() int = {
	tick_count += 1;
	return tick_count;
};

fn test_const_subslice() void = {
	let guard_before: u64 = 0x1122334455667788u64;
	let s = SUBSLICE_NONZERO;
	let guard_after: u64 = 0x99aabbccddeeff00u64;
	assert(guard_before == 0x1122334455667788u64);
	assert(guard_after == 0x99aabbccddeeff00u64);
	assert(len(s) == 2);
	assert(s[0] == 30 && s[1] == 40);

	// Zero-length subslice with start > 0 must preserve capacity >= 2 (static append fits)
	let z = SUBSLICE_ZERO_LEN;
	assert(len(z) == 0);
	static append(z, 77)!;
	static append(z, 88)!;
	assert(len(z) == 2 && z[0] == 77 && z[1] == 88);

	// Global zero-length subslice also preserves capacity
	assert(len(GLOBAL_ZERO_LEN) == 0);
	static append(GLOBAL_ZERO_LEN, 99)!;
	assert(len(GLOBAL_ZERO_LEN) == 1 && GLOBAL_ZERO_LEN[0] == 99);
};

fn test_for_each_iterator() void = {
	// 1. Nested named tagged-union alias in FOR_EACH_ITERATOR
	iter_step = 0;
	let seen_u8: u8 = 0;
	let seen_u64: u64 = 0;
	for (let v => next_inner()) {
		match (v) {
		case let a: u8 =>
			seen_u8 = a;
		case let b: u64 =>
			seen_u64 = b;
		};
	};
	assert(seen_u8 == 5u8);
	assert(seen_u64 == 1000000000000u64);

	// 2. Flattened subset tagged-union in FOR_EACH_ITERATOR
	sub_step = 0;
	let sum_sub: u64 = 0;
	for (let v => next_subset()) {
		match (v) {
		case let a: u8 =>
			sum_sub += a: u64;
		case let b: u16 =>
			sum_sub += b: u64;
		};
	};
	assert(sum_sub == 507u64);

	// 3. Non-aliasing of iterator source variable
	let cur: (int | done) = 42;
	let captured: int = 0;
	for (let v => cur) {
		cur = done;
		captured = v;
	};
	assert(captured == 42);

	// 4. Non-aliasing of tuple unpack in FOR_EACH_ITERATOR
	let pcur: ((int, int) | done) = (11, 22);
	let pa: int = 0;
	let pb: int = 0;
	for (let (a, b) => pcur) {
		pcur = done;
		pa = a;
		pb = b;
	};
	assert(pa == 11 && pb == 22);
};

fn test_append_expandable_once() void = {
	tick_count = 0;
	let s: []int = [];
	defer free(s);
	append(s, [tick()...], 3)!;
	assert(tick_count == 1);
	assert(len(s) == 3);
	assert(s[0] == 1 && s[1] == 1 && s[2] == 1);

	insert(s[1], [tick()...], 2)!;
	assert(tick_count == 2);
	assert(len(s) == 5);
	assert(s[0] == 1 && s[1] == 2 && s[2] == 2 && s[3] == 1 && s[4] == 1);
};

fn test_unensure_full_slice() void = {
	let s: []int = alloc([10, 20, 30, 40]...)!;
	defer free(s);
	// Delete 0 elements on a full slice (len == cap == 4): must not corrupt cap or data
	delete(s[0..0]);
	assert(len(s) == 4);
	assert(s[0] == 10 && s[1] == 20 && s[2] == 30 && s[3] == 40);
	// Append after zero-delete must properly grow and preserve all values
	append(s, 50)!;
	assert(len(s) == 5 && s[0] == 10 && s[4] == 50);
	// Shrink down to 1 element and verify data remains intact
	delete(s[1..5]);
	assert(len(s) == 1 && s[0] == 10);
};

export fn main() void = {
	test_const_subslice();
	test_for_each_iterator();
	test_append_expandable_once();
	test_unensure_full_slice();
};
