// OPT_LEVEL: -O3
// EXPECT_LIR_FORBIDS: .loop
// EXPECT_RET: 0
// Regression test: O3 full loop unrolling of a loop containing a 3-result
// multi-return call must allocate extra_results via pir_inst_alloc_results
// instead of indexing fixed results[2] out of bounds.

target "aarch64-apple-darwin"

func @triple(%x: i64) -> (i64, i64, i64) noinline nounwind {
.entry:
    %a = add.i64 %x, 1 [wrap]
    %b = add.i64 %x, 2 [wrap]
    %c = add.i64 %x, 3 [wrap]
    ret %a, %b, %c
}

func @sum_triples(%base: i64) -> i64 cc "c" noinline {
.entry:
    jmp .loop(0, %base)
.loop(%i: i64, %acc: i64):
    %cond = cmp_lt_s.i64 %i, 4
    br %cond, .body, .exit
.body:
    %a, %b, %c = call @triple(%i)
    %s1 = add.i64 %a, %b [wrap]
    %s2 = add.i64 %s1, %c [wrap]
    %na = add.i64 %acc, %s2 [wrap]
    %ni = add.i64 %i, 1 [wrap]
    jmp .loop(%ni, %na)
.exit:
    ret %acc
}

export func @main() -> i32 cc "c" {
.entry:
    // i=0: 1+2+3=6, i=1: 2+3+4=9, i=2: 3+4+5=12, i=3: 4+5+6=15 -> total 42 + 10 = 52
    %r = call @sum_triples(10)
    %ok = cmp_eq.i64 %r, 52
    %ret = select.i32 %ok, 0, 1
    ret %ret
}
