// Regression test for D2 M68k:
// 1. Weak function with dense switch jump table (must relocate jump-table entries
//    against a local anchor symbol `.Lfn_jt_*` rather than preemptible weak `fn_sym`).
// 2. Thread-local variable access (exercises `@TLSLE` + `__m68k_read_tp` on Linux/ELF
//    and bare-metal direct access on m68k-unknown-elf).
target "m68k-unknown-elf"

@t_accum = tls i32 = 10, align 4

weak func @weak_dispatch(%k: i32) -> i32 cc "c" noinline nounwind {
.entry:
    switch.i32 %k, default .def [
        0 -> .c0,
        1 -> .c1,
        2 -> .c2,
        3 -> .c3,
        4 -> .c4
    ]
.c0: ret 11
.c1: ret 22
.c2: ret 33
.c3: ret 44
.c4: ret 55
.def: ret 7
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %tp = addr @t_accum
    jmp .loop(0, 0)

.loop(%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, 6
    br %done, .check(%acc), .body

.body:
    %v  = call @weak_dispatch(%i)
    %tv = load.i32 %tp, align 4
    %nt = add.i32 %tv, %v [wrap]
    store.i32 %nt, %tp, align 4
    %na = add.i32 %acc, %v [wrap]
    %ni = add.i32 %i, 1 [wrap]
    jmp .loop(%ni, %na)

.check(%sum: i32):
    // sum = 11+22+33+44+55+7 = 172; t_accum = 10 + 172 = 182
    %final_t = load.i32 %tp, align 4
    %ok1 = cmp_eq.i32 %sum, 172
    %ok2 = cmp_eq.i32 %final_t, 182
    %ok  = and.i8 %ok1, %ok2
    br %ok, .pass, .fail

.pass: ret 0
.fail: ret 1
}
