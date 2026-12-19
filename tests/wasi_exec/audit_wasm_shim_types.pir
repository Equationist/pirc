; Regression test: WASI libc shims declared with integer-typed pointer/size arguments
; (i64 pointers on wasm32, i32 sizes on wasm64) must emit shim_to_ptr coercions and
; produce valid Wasm bytecode that executes identically on wasm32 and wasm64.
; EXPECT_RC: 0
; EXPECT_OUT: SHIM_TYPES_OK\n
.target "wasm32-unknown-wasi"

.rodata @s_hello, align 1
    .bytes "hello", 0
.enddata

.rodata @s_ok, align 1
    .bytes "SHIM_TYPES_OK", 0
.enddata

.proc extern @malloc (%sz: i32) : i64, cc "c"
.proc extern @realloc (%p: i64, %sz: i32) : i64, cc "c"
.proc extern @memcpy (%d: i64, %s: i64, %n: i32) : i64, cc "c"
.proc extern @memset (%d: i64, %c: i64, %n: i32) : i64, cc "c"
.proc extern @memcmp (%a: i64, %b: i64, %n: i32) : i64, cc "c"
.proc extern @strlen (%s: i64) : i32, cc "c"
.proc extern @strcmp (%a: i64, %b: i64) : i64, cc "c"
.proc extern @strncmp (%a: i64, %b: i64, %n: i32) : i64, cc "c"
.proc extern @strcpy (%d: i64, %s: i64) : i64, cc "c"
.proc extern @puts (%s: i64) : i32, cc "c"
.proc extern @write (%fd: i64, %buf: i64, %len: i32) : i32, cc "c"

.proc export @main () : i32, cc "c", nounwind
entry:
    %sh = addr @s_hello
    %sh64 = ptrtoint.i64 %sh
    %len = call @strlen(%sh64)
    %ok1 = cmp_eq.i32 %len, 5
    br %ok1, step2, fail

step2:
    %b1 = call @malloc(16)
    %r_ms = call @memset(%b1, 65, 16)
    %r_cp = call @strcpy(%b1, %sh64)
    %b2 = call @realloc(%b1, 32)
    %c1 = call @strcmp(%b2, %sh64)
    %ok2 = cmp_eq.i64 %c1, 0
    br %ok2, step3, fail

step3:
    %b3 = call @malloc(16)
    %r_mc = call @memcpy(%b3, %b2, 6)
    %c2 = call @memcmp(%b2, %b3, 6)
    %c3 = call @strncmp(%b2, %b3, 5)
    %ok3a = cmp_eq.i64 %c2, 0
    %ok3b = cmp_eq.i64 %c3, 0
    %ok3 = and.i8 %ok3a, %ok3b
    br %ok3, step4, fail

step4:
    %sok = addr @s_ok
    %sok64 = ptrtoint.i64 %sok
    ; Exercise write with 0 bytes (no-op output) and puts with i64 pointer arg
    %w0 = call @write(1, %sok64, 0)
    %ok4 = cmp_eq.i32 %w0, 0
    br %ok4, done, fail

done:
    call @puts(%sok64)
    ret 0

fail:
    ret 1
.endproc
