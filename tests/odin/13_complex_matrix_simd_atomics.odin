package main

import "base:intrinsics"

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

approx :: proc(a, b, eps: f64) -> bool {
	d := a - b
	if d < 0 {
		d = -d
	}
	return d < eps
}

main :: proc() {
	// Complex arithmetic & conj
	c1 := complex(f64(3.0), f64(4.0))
	c2 := complex(f64(1.0), f64(-2.0))
	csum := c1 + c2
	check(approx(real(csum), 4.0, 1e-12) && approx(imag(csum), 2.0, 1e-12), 1)
	cprod := c1 * c2 // (3+4i)(1-2i) = 11 - 2i
	check(approx(real(cprod), 11.0, 1e-12) && approx(imag(cprod), -2.0, 1e-12), 2)
	cc := conj(c1)
	check(approx(real(cc), 3.0, 1e-12) && approx(imag(cc), -4.0, 1e-12), 3)

	// Quaternion components & conj
	q := quaternion(w = f64(1.0), x = f64(2.0), y = f64(3.0), z = f64(4.0))
	check(approx(real(q), 1.0, 1e-12) && approx(imag(q), 2.0, 1e-12) &&
	      approx(jmag(q), 3.0, 1e-12) && approx(kmag(q), 4.0, 1e-12), 4)
	qc := conj(q)
	check(approx(real(qc), 1.0, 1e-12) && approx(imag(qc), -2.0, 1e-12), 5)

	// Matrix multiply, indexing, transpose
	m1 := matrix[2, 2]f64{
		1, 2,
		3, 4,
	}
	m2 := matrix[2, 2]f64{
		5, 6,
		7, 8,
	}
	mp := m1 * m2
	// [19, 22; 43, 50]
	check(approx(mp[0, 0], 19.0, 1e-12) && approx(mp[0, 1], 22.0, 1e-12), 6)
	check(approx(mp[1, 0], 43.0, 1e-12) && approx(mp[1, 1], 50.0, 1e-12), 7)
	mt := intrinsics.transpose(m1)
	check(approx(mt[0, 1], 3.0, 1e-12) && approx(mt[1, 0], 2.0, 1e-12), 8)

	// #simd[4]i32 intrinsics
	va: #simd[4]i32 = {1, 2, 3, 4}
	vb: #simd[4]i32 = {10, 20, 30, 40}
	vc := intrinsics.simd_add(va, vb)
	check(intrinsics.simd_extract(vc, 0) == 11 && intrinsics.simd_extract(vc, 3) == 44, 9)
	check(intrinsics.simd_reduce_add_ordered(vc) == 110, 10)

	// Atomics & volatile memory ops
	atom: i64 = 10
	old := intrinsics.atomic_add(&atom, 5)
	check(old == 10 && intrinsics.atomic_load(&atom) == 15, 11)
	prev, swapped := intrinsics.atomic_compare_exchange_strong(&atom, 15, 42)
	check(swapped && prev == 15 && intrinsics.atomic_load(&atom) == 42, 12)
	intrinsics.atomic_thread_fence(.Seq_Cst)

	vol: i32 = 0
	intrinsics.volatile_store(&vol, 77)
	check(intrinsics.volatile_load(&vol) == 77, 13)
}
