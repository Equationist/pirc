target "aarch64-apple-darwin"

sig @PingSig = (i32, i32) -> i32

func @classify_i8(%c: i8) -> i32 noinline {
.entry:
    switch.i8 %c, default .def [
        -20..-10 -> .b1,
        -5..5 -> .b2,
        6 -> .b3,
        48..57 -> .b4,
        100..120 -> .b5
    ]
.b1:
    ret 1
.b2:
    ret 2
.b3:
    ret 3
.b4:
    ret 4
.b5:
    ret 5
.def:
    ret 99
}

func @classify_i32(%v: i32) -> i32 noinline {
.entry:
    switch.i32 %v, default .def [
        -1000..-500 -> .r1,
        -3..3 -> .r2,
        10..20 -> .r3,
        100000..200000 -> .r4
    ]
.r1:
    ret 10
.r2:
    ret 20
.r3:
    ret 30
.r4:
    ret 40
.def:
    ret 0
}

func @pong(%n: i32, %acc: i32) -> i32 noinline {
.entry:
    %done = cmp_eq.i32 %n, 0
    br %done, .ret_bb, .step_bb
.ret_bb:
    ret %acc
.step_bb:
    %n1 = sub.i32 %n, 1
    %a1 = add.i32 %acc, 2
    %fp = addr @ping
    tailcall_indirect @PingSig, %fp(%n1, %a1)
}

func @ping(%n: i32, %acc: i32) -> i32 noinline {
.entry:
    %done = cmp_eq.i32 %n, 0
    br %done, .ret_bb, .step_bb
.ret_bb:
    ret %acc
.step_bb:
    %n1 = sub.i32 %n, 1
    %a1 = add.i32 %acc, 3
    tailcall @pong(%n1, %a1)
}

func @check_dyn_align(%n: iptr) -> i32 noinline {
.entry:
    %sp = stacksave
    %p = alloca_dyn %n, align 64
    %pi = ptrtoint.iptr %p
    %rem = and.iptr %pi, 63
    %aligned = cmp_eq.iptr %rem, 0
    store.i32 12345, %p, align 4
    %v = load.i32 %p, align 4
    stackrestore %sp
    %vok = cmp_eq.i32 %v, 12345
    %ok = and.i8 %aligned, %vok
    %res = zext.i32 %ok
    ret %res
}

export func @main() -> i32 cc "c" {
.entry:
    // 1. trap_if(0) and assume(1)
    %zero = const.i8 0
    %one  = const.i8 1
    trap_if %zero
    assume %one

    // 2. undef selected away cleanly
    %sel = select.i32 1, 42, undef
    %ok1 = cmp_eq.i32 %sel, 42
    br %ok1, .s2, .fail1

.s2:
    // 3. switch ranges on i8 (negative, zero-crossing, discrete, ASCII digits, default)
    %c0 = call @classify_i8(-15)
    %c1 = call @classify_i8(-5)
    %c2 = call @classify_i8(0)
    %c3 = call @classify_i8(5)
    %c4 = call @classify_i8(6)
    %c5 = call @classify_i8(53)
    %c6 = call @classify_i8(110)
    %c7 = call @classify_i8(-6)
    // 1 + 2 + 2 + 2 + 3 + 4 + 5 + 99 = 118
    %t0 = add.i32 %c0, %c1
    %t1 = add.i32 %t0, %c2
    %t2 = add.i32 %t1, %c3
    %t3 = add.i32 %t2, %c4
    %t4 = add.i32 %t3, %c5
    %t5 = add.i32 %t4, %c6
    %t6 = add.i32 %t5, %c7
    %ok2 = cmp_eq.i32 %t6, 118
    br %ok2, .s3, .fail2

.s3:
    // 4. switch ranges on i32
    %d0 = call @classify_i32(-750)
    %d1 = call @classify_i32(-3)
    %d2 = call @classify_i32(15)
    %d3 = call @classify_i32(150000)
    %d4 = call @classify_i32(500)
    // 10 + 20 + 30 + 40 + 0 = 100
    %u0 = add.i32 %d0, %d1
    %u1 = add.i32 %u0, %d2
    %u2 = add.i32 %u1, %d3
    %u3 = add.i32 %u2, %d4
    %ok3 = cmp_eq.i32 %u3, 100
    br %ok3, .s4, .fail3

.s4:
    // 5. Mutual recursion via tailcall + tailcall_indirect
    // 10 steps: 5 pings (+3) + 5 pongs (+2) = 25
    %tc = call @ping(10, 0)
    %ok4 = cmp_eq.i32 %tc, 25
    br %ok4, .s5, .fail4

.s5:
    // 6. Over-aligned alloca_dyn (align 64)
    %da = call @check_dyn_align(32)
    %ok5 = cmp_eq.i32 %da, 1
    br %ok5, .pass, .fail5

.pass:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
.fail3:
    ret 3
.fail4:
    ret 4
.fail5:
    ret 5
}
