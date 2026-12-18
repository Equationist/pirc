// Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
// Cross-platform portability probe for Hare (hare-pir).
// Returns 42 on full pass, or 1..8 identifying the failing sub-check.

type rec = struct {
	tag: i8,
	val: i32,
	half: i16,
	flag: u8,
	tail: i32,
};

type item = struct {
	k: i32,
	c: i8,
};

type pair = struct {
	a: i32,
	b: i32,
	tag: i8,
};

let g_tab: [4]i32 = [11, -22, 33, -44];
let g_acc: i32 = 100;

fn mutate_rec(p: *rec) void = {
	if (p.tag != -17 || p.val != 1193046 || p.half != -321 ||
		p.flag != 99 || p.tail != -77777) {
		p.val = -1;
		return;
	};
	p.tag = 23;
	p.val += 1000;
	p.half = 456;
	p.flag = 7;
	p.tail -= 223;
};

fn sum_items(arr: *[4]item) i32 = {
	let total: i32 = 0;
	for (let i: size = 0; i < 4; i += 1) {
		total += arr[i].k + (arr[i].c: i32);
	};
	return total;
};

fn sum10(a0: i8, a1: i32, a2: i16, a3: i32, a4: i8,
         a5: i32, a6: i16, a7: i32, a8: i8, a9: i32) i32 = {
	return (a0: i32) * 1 + a1 * 2 + (a2: i32) * 3 + a3 * 4 + (a4: i32) * 5 +
		a5 * 6 + (a6: i32) * 7 + a7 * 8 + (a8: i32) * 9 + a9 * 10;
};

fn transform_pair(p: pair) pair = {
	let out = pair {
		a = p.a + 10,
		b = p.b - 5,
		tag = (p.tag + 1): i8,
	};
	p.a = 999;
	p.b = -999;
	p.tag = 99;
	return out;
};

fn rec_mix(n: i32, x: i32) i32 = {
	if (n <= 0) {
		return x;
	};
	let a = x + n * 3;
	let b = x - n * 2;
	let c = sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10);
	let sub = rec_mix(n - 1, x + 1);
	return sub + a * 2 - b + (c + 55);
};

fn bump_global(idx: size, delta: i32) void = {
	g_acc += g_tab[idx] + delta;
	g_tab[idx] += 1;
};

fn dispatch(k: i32) i32 = {
	switch (k) {
	case 0 => return 3;
	case 1 => return 7;
	case 2 => return -5;
	case 5 => return 19;
	case 10 => return 31;
	case => return k * 2;
	};
};

fn check_widening(sb: i8, ub: u8, sh: i16, uh: u16, nv: i32, dv: i32, uv: u32) i32 = {
	if ((sb: i32) + (ub: i32) != 245) return 0;
	if ((sh: i32) + (uh: i32) != 39700) return 0;
	if (nv / dv != -3 || nv % dv != -2) return 0;
	if (((uv >> 8u32) & 0xFFu32) != 0x56u32) return 0;
	return 1;
};

export @symbol("port_test") fn port_test() i32 = {
	let r = rec { tag = -17, val = 1193046, half = -321, flag = 99, tail = -77777 };
	mutate_rec(&r);
	if (r.tag != 23 || r.val != 1194046 || r.half != 456 ||
		r.flag != 7 || r.tail != -78000) return 1;

	let items: [4]item = [
		item { k = 0, c = 0 },
		item { k = 0, c = 0 },
		item { k = 0, c = 0 },
		item { k = 0, c = 0 },
	];
	for (let i: size = 0; i < 4; i += 1) {
		let iv = (i + 1): i32;
		items[i].k = iv * 1000;
		items[i].c = (iv * 10): i8;
	};
	if (sum_items(&items) != 10100) return 2;

	if (sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10) != -55) return 3;

	let p = pair { a = 100, b = -30, tag = 5 };
	let q = transform_pair(p);
	if (q.a != 110 || q.b != -35 || q.tag != 6 ||
		p.a != 100 || p.b != -30 || p.tag != 5) return 4;

	if (rec_mix(5, 10) != 195) return 5;

	if (check_widening(-5, 250, -300, 40000, -17, 5, 0x12345678u32) == 0) return 6;

	bump_global(0, 5);
	bump_global(1, 10);
	bump_global(3, 44);
	if (g_acc != 104 || g_tab[0] + g_tab[1] + g_tab[2] + g_tab[3] != -19) return 7;

	let sw: i32 = 0;
	for (let k: i32 = 0; k <= 10; k += 1) {
		sw += dispatch(k);
	};
	if (sw != 129) return 8;

	return 42;
};
