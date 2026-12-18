// Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
// Cross-platform portability probe for V (v-pir).
// Returns 42 on full pass, or 1..8 identifying the failing sub-check.
module port_v

struct Rec {
mut:
	tag  i8
	val  i32
	half i16
	flag u8
	tail i32
}

struct Item {
mut:
	k i32
	c i8
}

struct Pair {
mut:
	a   i32
	b   i32
	tag i8
}

struct State {
mut:
	tab [4]i32
	acc i32
}

fn mutate_rec(mut p Rec) {
	if p.tag != i8(-17) || p.val != i32(1193046) || p.half != i16(-321) ||
		p.flag != u8(99) || p.tail != i32(-77777) {
		p.val = i32(-1)
		return
	}
	p.tag = i8(23)
	p.val += i32(1000)
	p.half = i16(456)
	p.flag = u8(7)
	p.tail -= i32(223)
}

fn sum_items(arr [4]Item) i32 {
	mut total := i32(0)
	for i := 0; i < 4; i++ {
		total += arr[i].k + i32(arr[i].c)
	}
	return total
}

fn sum10(a0 i8, a1 i32, a2 i16, a3 i32, a4 i8,
         a5 i32, a6 i16, a7 i32, a8 i8, a9 i32) i32 {
	return i32(a0) * i32(1) + a1 * i32(2) + i32(a2) * i32(3) + a3 * i32(4) + i32(a4) * i32(5) +
		a5 * i32(6) + i32(a6) * i32(7) + a7 * i32(8) + i32(a8) * i32(9) + a9 * i32(10)
}

fn transform_pair(p Pair) Pair {
	mut copy := p
	out := Pair{
		a: copy.a + i32(10)
		b: copy.b - i32(5)
		tag: i8(copy.tag + i8(1))
	}
	copy.a = i32(999)
	copy.b = i32(-999)
	copy.tag = i8(99)
	return out
}

fn rec_mix(n i32, x i32) i32 {
	if n <= i32(0) {
		return x
	}
	a := x + n * i32(3)
	b := x - n * i32(2)
	c := sum10(i8(1), i32(-2), i16(3), i32(-4), i8(5), i32(-6), i16(7), i32(-8), i8(9), i32(-10))
	sub := rec_mix(n - i32(1), x + i32(1))
	return sub + a * i32(2) - b + (c + i32(55))
}

fn bump_state(mut st State, idx i32, delta i32) {
	st.acc += st.tab[idx] + delta
	st.tab[idx] += i32(1)
}

fn dispatch(k i32) i32 {
	match k {
		0 { return i32(3) }
		1 { return i32(7) }
		2 { return i32(-5) }
		5 { return i32(19) }
		10 { return i32(31) }
		else { return k * i32(2) }
	}
}

fn check_widening(sb i8, ub u8, sh i16, uh u16, nv i32, dv i32, uv u32) i32 {
	if i32(sb) + i32(ub) != i32(245) {
		return i32(0)
	}
	if i32(sh) + i32(uh) != i32(39700) {
		return i32(0)
	}
	if nv / dv != i32(-3) || nv % dv != i32(-2) {
		return i32(0)
	}
	if ((uv >> u32(8)) & u32(0xFF)) != u32(0x56) {
		return i32(0)
	}
	return i32(1)
}

@[export: 'port_test']
pub fn port_test() i32 {
	mut r := Rec{
		tag: i8(-17)
		val: i32(1193046)
		half: i16(-321)
		flag: u8(99)
		tail: i32(-77777)
	}
	mutate_rec(mut r)
	if r.tag != i8(23) || r.val != i32(1194046) || r.half != i16(456) ||
		r.flag != u8(7) || r.tail != i32(-78000) {
		return i32(1)
	}

	mut items := [4]Item{}
	for i := 0; i < 4; i++ {
		iv := i32(i + 1)
		items[i] = Item{
			k: iv * i32(1000)
			c: i8(iv * i32(10))
		}
	}
	if sum_items(items) != i32(10100) {
		return i32(2)
	}

	if sum10(i8(1), i32(-2), i16(3), i32(-4), i8(5), i32(-6), i16(7), i32(-8), i8(9), i32(-10)) != i32(-55) {
		return i32(3)
	}

	p := Pair{
		a: i32(100)
		b: i32(-30)
		tag: i8(5)
	}
	q := transform_pair(p)
	if q.a != i32(110) || q.b != i32(-35) || q.tag != i8(6) ||
		p.a != i32(100) || p.b != i32(-30) || p.tag != i8(5) {
		return i32(4)
	}

	if rec_mix(i32(5), i32(10)) != i32(195) {
		return i32(5)
	}

	if check_widening(i8(-5), u8(250), i16(-300), u16(40000), i32(-17), i32(5), u32(0x12345678)) == i32(0) {
		return i32(6)
	}

	mut st := State{
		tab: [i32(11), i32(-22), i32(33), i32(-44)]!
		acc: i32(100)
	}
	bump_state(mut st, i32(0), i32(5))
	bump_state(mut st, i32(1), i32(10))
	bump_state(mut st, i32(3), i32(44))
	if st.acc != i32(104) || st.tab[0] + st.tab[1] + st.tab[2] + st.tab[3] != i32(-19) {
		return i32(7)
	}

	mut sw := i32(0)
	for k := i32(0); k <= i32(10); k++ {
		sw += dispatch(k)
	}
	if sw != i32(129) {
		return i32(8)
	}

	return i32(42)
}
