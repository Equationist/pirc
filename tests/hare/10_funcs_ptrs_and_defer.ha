// Test 10: Function pointers, aggregate byval/retbuf calls, recursion, and defer LIFO ordering.

type vec3 = struct {
	x: f64,
	y: f64,
	z: f64,
};

fn add_vec3(a: vec3, b: vec3) vec3 = {
	return vec3 { x = a.x + b.x, y = a.y + b.y, z = a.z + b.z };
};

fn apply(f: *fn(_: int, _: int) int, a: int, b: int) int = {
	return f(a, b);
};

fn mul_i(a: int, b: int) int = a * b;
fn sub_i(a: int, b: int) int = a - b;

let defer_log: [8]int = [0...];
let defer_pos: size = 0;

fn push_log(v: int) void = {
	defer_log[defer_pos] = v;
	defer_pos += 1;
};

fn test_defer_order() int = {
	defer push_log(1);
	defer push_log(2);
	{
		defer push_log(3);
		push_log(4);
	};
	push_log(5);
	return 42;
};

export fn main() void = {
	// Aggregate byval + retbuf
	let a = vec3 { x = 1.0, y = 2.0, z = 3.0 };
	let b = vec3 { x = 4.0, y = 5.0, z = 6.0 };
	let c = add_vec3(a, b);
	assert(c.x == 5.0 && c.y == 7.0 && c.z == 9.0);

	// Function pointers & double pointers
	assert(apply(&mul_i, 6, 7) == 42);
	assert(apply(&sub_i, 10, 3) == 7);
	let fp = &mul_i;
	let fpp = &fp;
	assert(fpp(8, 9) == 72);

	// Defer LIFO order across nested scopes and return
	assert(test_defer_order() == 42);
	assert(defer_pos == 5);
	assert(defer_log[0] == 4);
	assert(defer_log[1] == 3);
	assert(defer_log[2] == 5);
	assert(defer_log[3] == 2);
	assert(defer_log[4] == 1);
};
