// Test 08: Tuples, indexing, dynamic/static/for-each unpacking, and zero-sized tuple members.

fn divmod(a: int, b: int) (int, int) = {
	return (a / b, a % b);
};

export fn main() void = {
	let t: (int, str, bool) = (42, "hello", true);
	assert(t.0 == 42);
	assert(t.1 == "hello");
	assert(t.2 == true);

	let (q, r) = divmod(29, 6);
	assert(q == 4 && r == 5);

	// Tuple with zero-sized member
	let zt: (int, void, i64) = (7, void, 99);
	assert(zt.0 == 7 && zt.2 == 99);
	let (za, _, zb) = zt;
	assert(za == 7 && zb == 99);

	// For-each tuple unpacking
	let pairs: [_](int, int) = [(1, 10), (2, 20), (3, 30)];
	let sum_k = 0;
	let sum_v = 0;
	for (let (k, v) .. pairs) {
		sum_k += k;
		sum_v += v;
	};
	assert(sum_k == 6 && sum_v == 60);

	// Static tuple unpacking
	static let (sx, sy) = (100, 200);
	assert(sx == 100 && sy == 200);
	sx += 5;
	assert(sx == 105);
};
