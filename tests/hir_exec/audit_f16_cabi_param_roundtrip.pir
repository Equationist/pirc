; MODE: HIR
; EXPECT_RET: 0
; Regression: soft_float.c must sync fn->params[p].name with the new f32 carrier
; ValueDef name on cc "c" f16 parameters so emitted LIR round-trips cleanly.
.target "aarch64-apple-darwin"

.proc @f16_c_add (%a: f16, %b: f16) : f16, cc "c", nounwind, noinline
entry:
    %s = fadd.f16 %a, %b
    ret %s
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @f16_c_add(f16:0x3c00, f16:0x4000)
    %bits = bitcast.i16 %r
    %ok = cmp_eq.i16 %bits, 16896
    %z = zext.i32 %ok
    %ret = sub.i32 1, %z
    ret %ret
.endproc
