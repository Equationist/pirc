// Test 12: @init / @fini hooks (including duplicate names) and -D compile-time defines.

let init_count: int = 0;
let state: int = 10;

@init fn init() void = {
	init_count += 1;
	state *= 2;
};

@init fn init() void = {
	init_count += 1;
	state += 5;
};

@fini fn fini() void = {
	assert(state == 0);
};

@fini fn fini() void = {
	void;
};

export fn main() void = {
	assert(init_count == 2);
	assert(state == 25 || state == 30);
	assert(MAGIC_NUM == 42);
	state = 0;
};
