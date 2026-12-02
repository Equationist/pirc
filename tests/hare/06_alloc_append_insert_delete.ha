// Test 06: Heap alloc/free, dynamic & static append, insert, delete, and defer cleanup.

export fn main() void = {
	// Single object allocation
	let p = alloc(12345)!;
	defer free(p);
	assert(*p == 12345);
	*p = 67890;
	assert(*p == 67890);

	// Dynamic slice allocation with capacity
	let sl: []int = alloc([], 4)!;
	defer free(sl);
	assert(len(sl) == 0);

	append(sl, 10)!;
	append(sl, 20)!;
	append(sl, [30, 40, 50]...)!;
	assert(len(sl) == 5);
	assert(sl[0] == 10 && sl[4] == 50);

	// Expandable append with runtime length
	append(sl, [99...], 3)!;
	assert(len(sl) == 8);
	assert(sl[5] == 99 && sl[6] == 99 && sl[7] == 99);

	// Insert single & multi
	insert(sl[1], 15)!;
	assert(len(sl) == 9);
	assert(sl[0] == 10 && sl[1] == 15 && sl[2] == 20);
	insert(sl[0], [1, 2]...)!;
	assert(len(sl) == 11);
	assert(sl[0] == 1 && sl[1] == 2 && sl[2] == 10 && sl[3] == 15);

	// Delete single & range
	delete(sl[1]);
	assert(len(sl) == 10 && sl[0] == 1 && sl[1] == 10);
	delete(sl[6..10]);
	assert(len(sl) == 6);
	assert(sl[0] == 1 && sl[1] == 10 && sl[2] == 15 && sl[3] == 20 && sl[4] == 30 && sl[5] == 40);

	// Slice copy allocation & length-fill allocation
	let cp = alloc(sl...)!;
	defer free(cp);
	assert(len(cp) == 6 && cp[0] == 1 && cp[5] == 40);

	let filled: []int = alloc([5, 7...], 5)!;
	defer free(filled);
	assert(len(filled) == 5);
	assert(filled[0] == 5 && filled[1] == 7 && filled[4] == 7);

	// Static append & static delete on fixed backing buffer
	let backing: [4]int = [0...];
	let st = backing[..0];
	static append(st, 11)!;
	static append(st, 22)!;
	static append(st, 33)!;
	assert(len(st) == 3 && st[0] == 11 && st[2] == 33);
	static delete(st[1]);
	assert(len(st) == 2 && st[0] == 11 && st[1] == 33);
};
