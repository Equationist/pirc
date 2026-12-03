// Negative regression test: append(s, [1, 2, 3...], 1)! must abort (cap < init len).

export fn main() void = {
	let s: []int = [];
	defer free(s);
	let n: size = 1;
	append(s, [1, 2, 3...], n)!;
};
