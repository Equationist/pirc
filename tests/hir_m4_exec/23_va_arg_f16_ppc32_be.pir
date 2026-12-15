; MODE: HIR
; EXPECT_RET: 0
; Regression for LOW-3: va_arg.f16 on big-endian SysV PPC32 reads right-aligned i16 from GP save area.
.target "ppc32-unknown-elf"

.proc @vf16 (%n: i32, ...) : i32, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %h = va_arg.f16 %ap
    %k = va_arg.i32 %ap
    va_end %ap
    %hf = fpext.f32 %h
    %ok1 = fcmp_oeq.f32 %hf, 1.5
    %ok2 = cmp_eq.i32 %k, 55
    %ok = and.i8 %ok1, %ok2
    %r = select.i32 %ok, 0, 42
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %h = const.f16 f16:0x3e00
    %r = call @vf16(1, %h: f16, 55: i32)
    ret %r
.endproc
