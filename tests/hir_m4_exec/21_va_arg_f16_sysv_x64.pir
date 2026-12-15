; MODE: HIR
; EXPECT_RET: 0
; Regression for LOW-3 (va_arg.f16 GP vs FP save area) & LOW-15 (f16 imm in variadic args).
.target "x86_64-unknown-linux-gnu"

.proc @vf16 (%n: i32, ...) : i32, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %h1 = va_arg.f16 %ap
    %d = va_arg.f64 %ap
    %h2 = va_arg.f16 %ap
    %k = va_arg.i32 %ap
    va_end %ap
    %f1 = fpext.f32 %h1
    %f2 = fpext.f32 %h2
    %ok1 = fcmp_oeq.f32 %f1, 1.5
    %ok2 = fcmp_oeq.f64 %d, 3.25
    %ok3 = fcmp_oeq.f32 %f2, -2.5
    %ok4 = cmp_eq.i32 %k, 77
    %a12 = and.i8 %ok1, %ok2
    %a34 = and.i8 %ok3, %ok4
    %ok = and.i8 %a12, %a34
    %r = select.i32 %ok, 0, 42
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %h = const.f16 f16:0x3e00
    %r = call @vf16(1, %h: f16, 3.25: f64, f16:0xc100, 77: i32)
    ret %r
.endproc
