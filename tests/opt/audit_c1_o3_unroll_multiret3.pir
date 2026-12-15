; OPT_LEVEL: -O3
; EXPECT_LIR_FORBIDS: loop
; EXPECT_RET: 0
; Regression test: O3 full loop unrolling of a loop containing a 3-result
; multi-return call must allocate extra_results via pir_inst_alloc_results
; instead of indexing fixed results[2] out of bounds.

.target "aarch64-apple-darwin"

.proc @triple (%x: i64) : (i64, i64, i64), nounwind, noinline
entry:
    %a = add.i64 %x, 1
    %b = add.i64 %x, 2
    %c = add.i64 %x, 3
    ret %a, %b, %c
.endproc

.proc @sum_triples (%base: i64) : i64, cc "c", noinline
entry:
    jmp loop(0, %base)
loop (%i: i64, %acc: i64):
    %cond = cmp_lt_s.i64 %i, 4
    br %cond, body, exit
body:
    %a, %b, %c = call @triple(%i)
    %s1 = add.i64 %a, %b
    %s2 = add.i64 %s1, %c
    %na = add.i64 %acc, %s2
    %ni = add.i64 %i, 1
    jmp loop(%ni, %na)
exit:
    ret %acc
.endproc

.proc export @main () : i32, cc "c"
entry:
    %r = call @sum_triples(10)
    %ok = cmp_eq.i64 %r, 52
    %ret = select.i32 %ok, 0, 1
    ret %ret
.endproc
