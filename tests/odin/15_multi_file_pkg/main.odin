package multi_test

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

main :: proc() {
	p := HelperPair{3, 7}
	q := helper_scale(p, 4)
	if q.a != 12 || q.b != 28 {
		exit(1)
	}
	if q.a + q.b + HELPER_OFFSET != 140 {
		exit(2)
	}
}
