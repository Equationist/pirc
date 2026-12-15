; MODE: LIR
; Reject cc "c" multi-value return with vector exceeding target max_simd_bits.
.target "aarch64-apple-darwin"

.proc export @foo () : (v8f32, v8f32), cc "c"
entry:
    ret undef.v8f32, undef.v8f32
.endproc
