// Test 09: Tagged unions (nested & subset), match, if let, is/as, nullable ptrs, and error propagation.

type neg_err = !void;
type zero_err = !void;
type math_err = !(neg_err | zero_err);

type inner = (i32 | f64);
type outer = (inner | str | void);

fn safe_div(a: int, b: int) (int | math_err) = {
	if (b == 0) {
		return zero_err;
	};
	if (b < 0) {
		return neg_err;
	};
	return a / b;
};

fn compute(a: int, b: int) (int | math_err) = {
	let q = safe_div(a, b)?;
	return q * 10;
};

fn describe_outer(o: outer) int = {
	return match (o) {
	case let i: i32 => yield i: int;
	case let f: f64 => yield (f: int) + 100;
	case let s: str => yield (len(s): int) + 200;
	case void => yield 999;
	};
};

fn subset_check(o: (i32 | i64 | str)) int = {
	return match (o) {
	case let n: (i32 | i64) =>
		yield match (n) {
		case let a: i32 => yield a: int;
		case let b: i64 => yield b: int;
		};
	case str =>
		yield -1;
	};
};

export fn main() void = {
	// Nested tagged unions
	let o1: outer = 7i32;
	let o2: outer = 5.0;
	let o3: outer = "abcd";
	let o4: outer = void;
	assert(describe_outer(o1) == 7);
	assert(describe_outer(o2) == 105);
	assert(describe_outer(o3) == 204);
	assert(describe_outer(o4) == 999);

	// Subset tagged union match
	assert(subset_check(12i32) == 12);
	assert(subset_check(34i64) == 34);
	assert(subset_check("hi") == -1);

	// `is` and `as`
	assert(o1 is i32 && o1 is inner && !(o1 is str));
	assert(o1 as i32 == 7i32);

	// `if let`
	let got = if (let s: str = o3) len(s): int else -1;
	assert(got == 4);
	let miss = if (let s: str = o1) len(s): int else -1;
	assert(miss == -1);

	// Nullable pointer matching
	let x = 55;
	let np: nullable *int = &x;
	let v1 = match (np) {
	case let p: *int => yield *p;
	case null => yield -1;
	};
	assert(v1 == 55);
	np = null;
	assert(np is null);
	let v2 = match (np) {
	case let p: *int => yield *p;
	case null => yield -1;
	};
	assert(v2 == -1);

	// Error propagation `?` and `!`
	assert(compute(20, 4)! == 50);
	assert(compute(20, 0) is zero_err);
	assert(compute(20, -2) is neg_err);
};
