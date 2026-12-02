// Test 07: Strings, global data/structs/slices/tagged unions, static let, and @threadlocal.

type pair = struct {
	name: str,
	val: i64,
};

let g_counter: int = 100;
const g_msg: str = "hare-on-pir";
const g_empty: str = "";
let g_pair: pair = pair { name = "pi", val = 314 };
let g_slice: []int = [2, 4, 6, 8];
let g_tagged: (int | str) = "ok";
@threadlocal let tls_val: i64 = 777;

fn next_id() int = {
	static let cur: int = 10;
	cur += 1;
	return cur;
};

export fn main() void = {
	assert(g_msg == "hare-on-pir");
	assert(g_msg != "other");
	assert(len(g_msg) == 11);
	assert(g_empty == "");
	assert(len(g_empty) == 0);

	assert(g_counter == 100);
	g_counter += 23;
	assert(g_counter == 123);

	assert(g_pair.name == "pi" && g_pair.val == 314);
	assert(len(g_slice) == 4 && g_slice[0] == 2 && g_slice[3] == 8);
	g_slice[1] = 40;
	assert(g_slice[1] == 40);

	assert(g_tagged is str);
	assert(g_tagged as str == "ok");
	g_tagged = 99;
	assert(g_tagged is int && g_tagged as int == 99);

	assert(next_id() == 11);
	assert(next_id() == 12);
	assert(next_id() == 13);

	assert(tls_val == 777);
	tls_val = 888;
	assert(tls_val == 888);
};
