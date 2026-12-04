package main

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

classify :: proc(n: int) -> int {
	switch n {
	case 0:
		return 100
	case 1..=5:
		return 200
	case 6..<10:
		return 300
	case 10, 20:
		return 400
	case:
		return -1
	}
}

test_fallthrough :: proc(x: int) -> int {
	acc := 0
	switch x {
	case 1:
		acc += 10
		fallthrough
	case 2:
		acc += 20
	case 3:
		acc += 30
	}
	return acc
}

main :: proc() {
	// if with init statement & ternary
	if v := 21 * 2; v == 42 {
		check(true, 1)
	} else {
		check(false, 1)
	}
	t := 10 if (3 < 5) else 20
	check(t == 10, 2)
	t2 := (3 > 5) ? 10 : 20
	check(t2 == 20, 3)

	// C-style for loop
	sum := 0
	for i := 1; i <= 10; i += 1 {
		sum += i
	}
	check(sum == 55, 4)

	// Range loops (exclusive, inclusive, reverse)
	r1 := 0
	for i in 0..<5 {
		r1 += i
	}
	check(r1 == 10, 5)

	r2 := 0
	for i in 1..=5 {
		r2 += i
	}
	check(r2 == 15, 6)

	rev_arr := [4]int{1, 2, 3, 4}
	rev_acc := 0
	#reverse for x in rev_arr {
		rev_acc = rev_acc * 10 + x
	}
	check(rev_acc == 4321, 7)

	// Labeled break & continue
	found := 0
	outer: for i in 0..<5 {
		for j in 0..<5 {
			if i == 2 && j == 3 {
				found = i * 10 + j
				break outer
			}
		}
	}
	check(found == 23, 8)

	// Switch with ranges & fallthrough
	check(classify(0) == 100, 9)
	check(classify(3) == 200, 10)
	check(classify(5) == 200, 11)
	check(classify(6) == 300, 12)
	check(classify(9) == 300, 13)
	check(classify(10) == 400, 14)
	check(classify(20) == 400, 15)
	check(classify(99) == -1, 16)
	check(test_fallthrough(1) == 30, 17)
	check(test_fallthrough(2) == 20, 18)

	// Tagless switch & string switch
	score := 85
	grade := 0
	switch {
	case score >= 90: grade = 1
	case score >= 80: grade = 2
	case:             grade = 3
	}
	check(grade == 2, 19)

	word := "odin"
	wcode := 0
	switch word {
	case "c":    wcode = 1
	case "odin": wcode = 42
	case:        wcode = -1
	}
	check(wcode == 42, 20)
}
