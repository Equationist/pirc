// Test 11: Hare variadics (`T...`) and native PIR C variadics (`vastart`/`vaarg`/`vaend`/copy).

fn sum_hare_var(vals: int...) int = {
	let s = 0;
	for (let v .. vals) {
		s += v;
	};
	return s;
};

fn sum_c_var(n: int, ...) int = {
	let ap = vastart();
	defer vaend(ap);
	let ap2 = ap;
	defer vaend(ap2);

	let s1 = 0;
	for (let i = 0; i < n; i += 1) {
		s1 += vaarg(ap, int);
	};
	let s2 = 0;
	for (let i = 0; i < n; i += 1) {
		vaarg(ap2, void);
		s2 += vaarg(ap2, int);
	};
	assert(s1 == s2);
	return s1;
};

fn sum_mixed_c_var(n: int, ...) f64 = {
	let ap = vastart();
	defer vaend(ap);
	let a = vaarg(ap, int);
	let b = vaarg(ap, f64);
	let c = vaarg(ap, i64);
	return (a: f64) + b + (c: f64) + (n: f64);
};

fn zero_fixed_c_var(...) int = {
	let ap = vastart();
	defer vaend(ap);
	let x = vaarg(ap, int);
	let y = vaarg(ap, int);
	return x + y;
};

export fn main() void = {
	// Hare variadics
	assert(sum_hare_var() == 0);
	assert(sum_hare_var(1, 2, 3, 4) == 10);
	let arr = [10, 20, 30];
	assert(sum_hare_var(arr...) == 60);

	// C variadics
	assert(sum_c_var(4, 10, 20, 30, 40) == 100);
	assert(sum_c_var(3, void, 5, 6, void, 7) == 18);
	assert(sum_mixed_c_var(1, 10, 2.5, 100i64) == 113.5);
	assert(zero_fixed_c_var(1337, 42) == 1379);
};
