// OPT_LEVEL: -O2
// EXPECT_LIR_CONTAINS: rem_u.i16
// Regression test: divrem_to_mulsub must NOT rewrite rem_u(undef, %y) using div_u(undef, %y).

target "msp430-unknown-elf"

export func @divrem_undef(%y: i16) -> i16 cc "c" {
.entry:
    %q = div_u.i16 undef, %y
    %r = rem_u.i16 undef, %y
    %s = add.i16 %q, %r [wrap]
    ret %s
}
