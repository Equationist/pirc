// Test 05: Bounded arrays, expandable arrays, unbounded pointers, subslicing, and slice assignment.

fn sum_slice(s: []int) int = {
	let acc = 0;
	for (let i = 0z; i < len(s); i += 1) {
		acc += s[i];
	};
	return acc;
};

export fn main() void = {
	// Expandable array literal
	let a: [6]int = [1, 2, 9...];
	assert(len(a) == 6);
	assert(a[0] == 1 && a[1] == 2 && a[2] == 9 && a[3] == 9 && a[4] == 9 && a[5] == 9);
	assert(sum_slice(a) == 39);

	// Subslicing
	let s1 = a[1..5];
	assert(len(s1) == 4);
	assert(s1[0] == 2 && s1[1] == 9 && s1[3] == 9);
	let s2 = s1[1..];
	assert(len(s2) == 3 && s2[0] == 9);
	let s3 = s1[..2];
	assert(len(s3) == 2 && s3[0] == 2 && s3[1] == 9);

	// Slice assignment from slice (overlapping memmove!)
	let buf: [6]int = [10, 20, 30, 40, 50, 60];
	buf[1..4] = buf[0..3];
	assert(buf[0] == 10 && buf[1] == 10 && buf[2] == 20 && buf[3] == 30 && buf[4] == 50);

	// Slice assignment from expandable array
	buf[2..6] = [7, 8...];
	assert(buf[2] == 7 && buf[3] == 8 && buf[4] == 8 && buf[5] == 8);

	// Unbounded array pointer
	let uptr: *[*]int = &buf: *[*]int;
	assert(uptr[0] == 10 && uptr[2] == 7 && uptr[5] == 8);
	let uview = uptr[2..5];
	assert(len(uview) == 3 && uview[0] == 7 && uview[1] == 8 && uview[2] == 8);
};
