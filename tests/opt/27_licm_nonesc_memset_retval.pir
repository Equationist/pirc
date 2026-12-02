// OPT_LEVEL: -O2
// EXPECT_RET: 6
// Regression (OPT-6): LICM non-escaping alloca analysis must treat a used
// return value of memset/memcpy/memmove as aliasing/escaping dst.

extern func @memset(%dst: ptr, %c: i32, %n: i64) -> ptr cc "c"

export func @main() -> i32 {
.entry:
    %buf = alloca i32, align 4
    %alias_p = call @memset(%buf, 0, 4)
    jmp .header(0, 0)
.header(%i: i32, %sum: i32):
    %c = cmp_lt_s.i32 %i, 4
    br %c, .body, .exit
.body:
    %v = load.i32 %buf, align 4
    %nsum = add.i32 %sum, %v [wrap]
    %ni = add.i32 %i, 1 [wrap]
    store.i32 %ni, %alias_p, align 4
    jmp .header(%ni, %nsum)
.exit:
    ret %sum
}
