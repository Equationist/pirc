module main

fn classify(n int) string {
	return match n {
		0 { 'zero' }
		1, 2, 3 { 'small' }
		4...10 { 'medium' }
		else { 'other' }
	}
}

fn defer_test(mut log []int, early bool) int {
	defer {
		log << 10
	}
	if early {
		defer {
			log << 20
		}
		return 1
	}
	defer {
		log << 30
	}
	return 2
}

fn main() {
	// if expression
	for i in 0 .. 5 {
		tag := if i % 2 == 0 { 'even' } else { 'odd' }
		println('if ${i}: ${tag} ${classify(i * 2)}')
	}

	// C-style loop
	mut total := 0
	for i := 1; i <= 10; i++ {
		if i == 5 {
			continue
		}
		if i == 9 {
			break
		}
		total += i
	}
	println('cfor: ${total}')

	// Labeled break & continue
	mut hits := 0
	outer: for i in 0 .. 5 {
		for j in 0 .. 5 {
			if j == 2 {
				continue outer
			}
			if i == 3 && j == 1 {
				break outer
			}
			hits++
		}
	}
	println('labeled: ${hits}')

	// defer LIFO & early return
	mut log1 := []int{}
	r1 := defer_test(mut log1, true)
	mut log2 := []int{}
	r2 := defer_test(mut log2, false)
	println('defer1: ${r1} ${log1}')
	println('defer2: ${r2} ${log2}')
}
