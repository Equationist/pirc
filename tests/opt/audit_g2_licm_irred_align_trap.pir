// OPT_LEVEL: -O2
// EXPECT_RET: 6
// EXPECT_IN_LOOP: store.i32
// Regression:
// 1. LICM store promotion must not promote across irreducible inner sub-cycles.
// 2. LICM Case B store sinking must not over-align an exit store on 0-trip loops
//    when forwarding a lower-aligned preheader store.
// 3. LICM Case B store sinking must not sink stores past trapping instructions in lp.

target "x86_64-unknown-linux-gnu"

@g_irred = global i32 = 0, align 4
@flag_g  = global i32 = 0, align 4
@buf_un  = global i64 = 0, align 8
@zero_n  = global i32 = 0, align 4
@g_trap  = global i32 = 0, align 4

func @test_irred() -> i32 noinline {
.entry:
    %p = addr @g_irred
    %pf = addr @flag_g
    %f = load.i32 %pf, align 4 [volatile]
    store.i32 0, %p, align 4
    jmp .hdr(0)

.hdr(%outer: i32):
    %c0 = cmp_lt_s.i32 %outer, 2
    br %c0, .body_sel, .exit

.body_sel:
    %b0 = cmp_ne.i32 %f, 0
    br %b0, .B(0), .A(0)

.B(%k_b: i32):
    %nb = add.i32 %k_b, 1 [wrap]
    %c1 = cmp_ne.i32 %f, 2
    br %c1, .A(%nb), .B2(%nb)

.B2(%k_b2: i32):
    %nb2 = add.i32 %k_b2, 2 [wrap]
    jmp .A(%nb2)

.A(%k: i32):
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1 [wrap]
    store.i32 %nv, %p, align 4
    %nk = add.i32 %k, 1 [wrap]
    %more = cmp_lt_s.i32 %nk, 5
    br %more, .B(%nk), .latch

.latch:
    %no = add.i32 %outer, 1 [wrap]
    jmp .hdr(%no)

.exit:
    %res = load.i32 %p, align 4
    ret %res
}

func @test_align_zero_trip() -> i32 noinline {
.entry:
    %b = addr @buf_un
    %p = ptr_add.i64 %b, 1
    %pn = addr @zero_n
    %n = load.i32 %pn, align 4 [volatile]
    store.i32 0, %p, align 1
    jmp .hdr(0)

.hdr(%i: i32):
    %c = cmp_lt_s.i32 %i, %n
    br %c, .body, .exit

.body:
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1 [wrap]
    store.i32 %nv, %p, align 4
    %ni = add.i32 %i, 1 [wrap]
    jmp .hdr(%ni)

.exit:
    %r = load.i32 %p, align 1
    ret %r
}

export func @test_trap_sink(%n: i32, %d: i32) -> i32 noinline {
.entry:
    %p = addr @g_trap
    store.i32 0, %p, align 4
    jmp .hdr(0)

.hdr(%i: i32):
    %c = cmp_lt_s.i32 %i, %n
    br %c, .body, .exit

.body:
    %v = load.i32 %p, align 4
    %nv = add.i32 %v, 1 [wrap]
    store.i32 %nv, %p, align 4
    %q = div_s.i32 100, %d [trap]
    %ni = add.i32 %i, %q [wrap]
    jmp .hdr(%ni)

.exit:
    %r = load.i32 %p, align 4
    ret %r
}

export func @main() -> i32 cc "c" {
.entry:
    %a = call @test_irred()
    %b = call @test_align_zero_trip()
    %r = add.i32 %a, %b [wrap]
    ret %r
}
