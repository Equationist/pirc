// OPT_LEVEL: -O2
// EXPECT_RET: 37
// Regression (OPT-9): licm_try_sink_past_inner_loop must check switch default
// target arguments (via pir_inst_uses_val) before sinking preheader values.

@g = global i32 = 7, align 4

export func @main() -> i32 {
.entry:
    %p = addr @g
    %x = load.i32 %p, align 4
    %k = add.i32 %x, 10 [wrap]
    jmp .header(0, 0)
.header(%i: i32, %acc: i32):
    %c = cmp_lt_s.i32 %i, 3
    br %c, .body, .exit
.body:
    %ni = add.i32 %i, 1 [wrap]
    switch.i32 %i, default .latch(%k) [
        0 -> .latch(1),
        1 -> .latch(2)
    ]
.latch(%val: i32):
    %nacc = add.i32 %acc, %val [wrap]
    jmp .header(%ni, %nacc)
.exit:
    %r = add.i32 %acc, %k [wrap]
    ret %r
}
