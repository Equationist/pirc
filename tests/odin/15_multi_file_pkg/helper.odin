package multi_test

HelperPair :: struct {
	a: i32,
	b: i32,
}

helper_scale :: proc(p: HelperPair, k: i32) -> HelperPair {
	return HelperPair{a = p.a * k, b = p.b * k}
}

HELPER_OFFSET :: 100
