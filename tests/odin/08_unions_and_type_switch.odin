package main

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

Circle :: struct {
	r: i32,
}

Rect :: struct {
	w, h: i32,
}

Shape :: union {
	Circle,
	Rect,
	i32,
}

NonNil :: union #no_nil {
	i32,
	f64,
}

area_score :: proc(s: Shape) -> i32 {
	switch v in s {
	case Circle:
		return v.r * v.r * 3
	case Rect:
		return v.w * v.h
	case i32:
		return v
	case:
		return -1
	}
}

inspect_any :: proc(a: any) -> i32 {
	switch v in a {
	case i32:
		return v + 100
	case Rect:
		return v.w + v.h
	case:
		return -1
	}
}

main :: proc() {
	// Nullable tagged union
	s: Shape
	check(s == nil, 1)
	check(area_score(s) == -1, 2)

	s = Circle{r = 4}
	check(s != nil, 3)
	check(area_score(s) == 48, 4)

	// Type assertion (optional-ok & direct)
	c, ok_c := s.(Circle)
	check(ok_c && c.r == 4, 5)
	_, ok_r := s.(Rect)
	check(!ok_r, 6)

	s = Rect{w = 5, h = 6}
	check(area_score(s) == 30, 7)

	// By-ref type switch mutation
	switch &v in s {
	case Rect:
		v.w = 10
	case Circle:
	case i32:
	}
	check(s.(Rect).w == 10, 8)

	// #no_nil union
	nn: NonNil = i32(77)
	check(nn.(i32) == 77, 9)
	nn = f64(2.5)
	check(nn.(f64) == 2.5, 10)

	// Maybe(^T) pointer-optimized union (no separate tag)
	val: i32 = 123
	mp: Maybe(^i32) = nil
	check(mp == nil, 11)
	mp = &val
	check(mp != nil, 12)
	ptr, ok_p := mp.(^i32)
	check(ok_p && ptr^ == 123, 13)

	// `any`, `typeid_of`, `type_info_of`
	n: i32 = 25
	check(inspect_any(n) == 125, 14)
	r := Rect{w = 7, h = 8}
	check(inspect_any(r) == 15, 15)
	check(typeid_of(i32) != typeid_of(i64), 16)
	ti := type_info_of(typeid_of(Rect))
	check(ti != nil && ti.size == size_of(Rect), 17)
}
