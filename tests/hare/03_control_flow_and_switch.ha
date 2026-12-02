// Test 03: Control flow, native PIR switch, labeled yield/break/continue, and for-iterators.

type tok = enum {
	EOF,
	NUM,
	ADD,
	SUB,
};

type counter = struct {
	cur: int,
	limit: int,
};

fn next_item(c: *counter) (int | done) = {
	if (c.cur >= c.limit) {
		return done;
	};
	let v = c.cur;
	c.cur += 1;
	return v;
};

fn classify_int(x: int) int = {
	return switch (x) {
	case 0 =>
		yield 100;
	case 1, 2, 3 =>
		yield 200;
	case 10, 20 =>
		yield 300;
	case =>
		yield -1;
	};
};

fn classify_str(s: str) int = {
	return switch (s) {
	case "alpha", "beta" =>
		yield 1;
	case "gamma" =>
		yield 2;
	case =>
		yield 0;
	};
};

fn classify_tok(t: tok) int = {
	return switch (t) {
	case tok::EOF => yield 0;
	case tok::NUM => yield 1;
	case tok::ADD, tok::SUB => yield 2;
	};
};

export fn main() void = {
	assert(classify_int(0) == 100);
	assert(classify_int(2) == 200);
	assert(classify_int(20) == 300);
	assert(classify_int(99) == -1);

	assert(classify_str("alpha") == 1);
	assert(classify_str("beta") == 1);
	assert(classify_str("gamma") == 2);
	assert(classify_str("delta") == 0);

	assert(classify_tok(tok::EOF) == 0);
	assert(classify_tok(tok::ADD) == 2);
	assert(classify_tok(tok::SUB) == 2);

	// Labeled compound block with yield
	let y = :blk {
		let sum = 0;
		for (let i = 1; i <= 5; i += 1) {
			sum += i;
			if (sum > 10) {
				yield :blk, sum;
			};
		};
		yield :blk, -1;
	};
	assert(y == 15);

	// Labeled outer break/continue & for-else
	let found = for :outer (let i = 0; i < 5; i += 1) {
		for (let j = 0; j < 5; j += 1) {
			if (j == 2) {
				continue;
			};
			if (i * 10 + j == 34) {
				break :outer, i * 100 + j;
			};
		};
	} else {
		yield -1;
	};
	assert(found == 304);

	let not_found = for (let i = 0; i < 3; i += 1) {
		if (i == 99) {
			break 1;
		};
	} else {
		yield 77;
	};
	assert(not_found == 77);

	// For-each value & pointer over array
	let arr = [1, 2, 3, 4];
	for (let p &.. arr) {
		*p *= 10;
	};
	let total = 0;
	for (let v .. arr) {
		total += v;
	};
	assert(total == 100);

	// For-each iterator returning (int | done)
	let ctr = counter { cur = 1, limit = 6 };
	let isum = 0;
	for (let n => next_item(&ctr)) {
		isum += n;
	};
	assert(isum == 15);
};
