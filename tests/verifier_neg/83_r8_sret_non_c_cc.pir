; Reject lowered C ABI return metadata on non-C calling convention
.target "aarch64-apple-darwin"

.proc export @f (%out: ptr) : void, cc "internal", sret_x8
entry:
    ret
.endproc
