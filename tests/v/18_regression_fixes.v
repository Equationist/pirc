module main

import os
import sync.stdatomic

fn C.sscanf(s &char, fmt &char, ...voidptr) int
fn C.close(fd int) int

// Bug 2: User functions in `module main` named after libc symbols must NOT hijack `C.*` externs.
fn write(x int) int {
	return x * 3 + 1
}

fn close(x int) int {
	return x * 5 + 2
}

// Bug 5: Narrow-integer shifts (u8/i8/u16/i16) with shift counts >= width must widen to i32,
// matching V/C integer promotion rather than wrapping mod 8 / mod 16.
@[noinline]
fn test_narrow_shifts(a u8, b_pos i8, b_neg i8, c u16, d_pos i16, d_neg i16, s8 u8, s16 u16) (u8, u8, i8, i8, u8, u16, u16, i16, i16) {
	shl_u8 := a << s8
	lshr_u8 := a >> s8
	ashr_i8_ovf := b_pos >> s8
	ashr_i8_neg := b_neg >> u8(2)
	ushr_i8 := u8(b_neg >>> u8(4))
	shl_u16 := c << s16
	lshr_u16 := c >> s16
	ashr_i16_ovf := d_pos >> s16
	ashr_i16_neg := d_neg >> u16(2)
	return shl_u8, lshr_u8, ashr_i8_ovf, ashr_i8_neg, ushr_i8, shl_u16, lshr_u16, ashr_i16_ovf, ashr_i16_neg
}

// Bug 7: Parallel aggregate phi swap in a loop (requires scratch-slot staging when >1 agg phi).
struct Pair {
	x i64
	y i64
}

@[noinline]
fn swap_pairs_in_loop(n int) (Pair, Pair) {
	mut p := Pair{
		x: 11
		y: 22
	}
	mut q := Pair{
		x: 33
		y: 44
	}
	for i := 0; i < n; i++ {
		next_p := q
		next_q := p
		p = next_p
		q = next_q
	}
	return p, q
}

fn main() {
	// 1. Aggregate -> scalar .bitcast (os.execute runs posix_spawn via v_os_execute_capture_start)
	res := os.execute('echo vpir_exec_ok')
	println('exec: code=${res.exit_code} out=${res.output.trim_space()}')

	// 2. Non-exported user `write`/`close` must not hijack `C.write` (used by println) or `C.close`
	w := write(10)
	cl := close(7)
	bad_fd := C.close(-1)
	println('names: write=${w} close=${cl} c_close_bad=${bad_fd < 0}')

	// 3. Variadic C extern with address taken before call (must not crash / SIGBUS)
	fn_addr := voidptr(C.sscanf)
	mut parsed_a := 0
	mut parsed_b := 0
	n_parsed := unsafe { C.sscanf(c'123 456', c'%d %d', &parsed_a, &parsed_b) }
	println('sscanf: has_ptr=${fn_addr != unsafe { nil }} n=${n_parsed} a=${parsed_a} b=${parsed_b}')

	// 4. Pointer atomic add/sub (must lower via iptr_t + inttoptr.ptr and pass --verify-hir)
	_ = stdatomic.new_atomic(i64(0))
	mut base := unsafe { voidptr(usize(0x1000)) }
	old1 := unsafe { C.atomic_fetch_add_ptr(&base, voidptr(usize(0x20))) }
	old2 := unsafe { C.atomic_fetch_sub_ptr(&base, voidptr(usize(0x08))) }
	println('ptr_atomic: old1=${usize(old1):x} old2=${usize(old2):x} cur=${usize(base):x}')

	// 5. Narrow-integer shifts >= width and signed/unsigned narrow right shifts
	r1, r2, r3, r4, r5, r6, r7, r8, r9 := test_narrow_shifts(u8(0x81), i8(64), i8(-8), u16(0x8001),
		i16(64), i16(-16), u8(8), u16(16))
	println('shifts: ${r1},${r2},${r3},${r4},${r5},${r6},${r7},${r8},${r9}')

	// 6. C pointer/fn-pointer macro probing (C.SIG_IGN, C.MAP_FAILED)
	sig_ign_val := usize(C.SIG_IGN)
	println('c_macro: sig_ign=${sig_ign_val}')

	// 7. Parallel aggregate phi swap in a loop
	p3, q3 := swap_pairs_in_loop(3)
	p4, q4 := swap_pairs_in_loop(4)
	println('phi_swap: odd=(${p3.x},${p3.y}|${q3.x},${q3.y}) even=(${p4.x},${p4.y}|${q4.x},${q4.y})')
}
