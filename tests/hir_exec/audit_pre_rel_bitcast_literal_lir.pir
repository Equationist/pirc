; MODE: HIR
; EXPECT_RET: 0
; Regression for pre-release audit: bitcast of typed float literal lowered to store
; in wide_int.c (i64 on 32-bit target) and simd.c (v2i32) must clear has_explicit_type
; so --emit-lir output re-parses and verifies cleanly.
.target "riscv32-unknown-elf"

.proc export @main () : i32, cc "c", nounwind
entry:
    %b64 = bitcast.i64 1.5: f64
    %lo  = trunc.i32 %b64
    %sh  = shr.i64 %b64, 32
    %hi  = trunc.i32 %sh
    %v   = bitcast.v2i32 1.5: f64
    %v0  = extract.v2i32 %v, 0
    %v1  = extract.v2i32 %v, 1
    ; IEEE-754 1.5 double = 0x3FF8000000000000 (hi = 0x3FF80000 = 1073217536, lo = 0)
    %c0  = cmp_eq.i32 %lo, 0
    %c1  = cmp_eq.i32 %hi, 1073217536
    %c2  = cmp_eq.i32 %v0, 0
    %c3  = cmp_eq.i32 %v1, 1073217536
    %a0  = and.i8 %c0, %c1
    %a1  = and.i8 %c2, %c3
    %ok  = and.i8 %a0, %a1
    %r   = select.i32 %ok, 0, 1
    ret %r
.endproc
