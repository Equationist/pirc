package main

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

main :: proc() {
	s1 := "hello"
	s2 := "world"
	check(len(s1) == 5, 1)
	check(s1 == "hello", 2)
	check(s1 != s2, 3)
	check(s1 < s2, 4)
	check(s2 > s1, 5)
	check(s1[0] == 'h' && s1[4] == 'o', 6)

	// Substring slicing
	sub := s1[1:4]
	check(sub == "ell" && len(sub) == 3, 7)

	// Cstring conversion & len
	cs: cstring = "odin_lang"
	check(len(cs) == 9, 8)
	s3 := string(cs)
	check(s3 == "odin_lang" && len(s3) == 9, 9)

	// UTF-8 rune iteration
	ascii := "ABC"
	sum: rune = 0
	idx_sum := 0
	for ch, i in ascii {
		sum += ch
		idx_sum += i
	}
	check(sum == ('A' + 'B' + 'C'), 10)
	check(idx_sum == 3, 11)

	// Multi-byte UTF-8 string
	utf := "a\u00e9z" // 'a' (1B), 'é' (2B, U+00E9), 'z' (1B)
	check(len(utf) == 4, 12)
	runes: [3]rune
	offsets: [3]int
	k := 0
	for r, off in utf {
		runes[k] = r
		offsets[k] = off
		k += 1
	}
	check(k == 3, 13)
	check(runes[0] == 'a' && runes[1] == 0x00e9 && runes[2] == 'z', 14)
	check(offsets[0] == 0 && offsets[1] == 1 && offsets[2] == 3, 15)
}
