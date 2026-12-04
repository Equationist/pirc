package main

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

Perm :: enum u8 {
	Read  = 0,
	Write = 1,
	Exec  = 2,
	Admin = 3,
}

Perms :: bit_set[Perm; u8]

SmallSet :: bit_set[10..=20; u16]

main :: proc() {
	// Enum iteration
	enum_sum := 0
	for p in Perm {
		enum_sum += int(p)
	}
	check(enum_sum == 6, 1)

	// BitSet operations: in, not_in, union (+ / |), intersection (&), diff (-), symdiff (~), subset (<=, <)
	a := Perms{.Read, .Write}
	b := Perms{.Write, .Exec}
	check(.Read in a, 2)
	check(.Exec not_in a, 3)

	u := a + b
	check(u == Perms{.Read, .Write, .Exec}, 4)

	inter := a & b
	check(inter == Perms{.Write}, 5)

	diff := a - b
	check(diff == Perms{.Read}, 6)

	sym := a ~ b
	check(sym == Perms{.Read, .Exec}, 7)

	check(inter <= a && inter < a, 8)
	check(!(a < a) && (a <= a), 9)

	a += {.Admin}
	check(.Admin in a, 10)
	a -= {.Read}
	check(.Read not_in a, 11)

	// Non-zero lower bound bit_set
	s := SmallSet{10, 15, 20}
	check(10 in s && 15 in s && 20 in s && 11 not_in s, 12)
	s += {12}
	check(12 in s, 13)
}
