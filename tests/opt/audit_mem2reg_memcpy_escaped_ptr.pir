; OPT_LEVEL: -O2
; EXPECT_RET: 42
; EXPECT_LIR_CONTAINS: call @memcpy
; Regression (Audit Issue 04 follow-up): when source and destination allocas
; escape to unknown calls, mem2reg must NOT scalarize memcpy into load.i64 /
; store.i64 (which would strip PirPtrTag / stacksave token provenance).

.target "x86_64-unknown-linux-gnu"

.proc @write_ptr (%dst: ptr, %tok: ptr) : void, nounwind, noinline
entry:
    store.ptr %tok, %dst, align 8
    ret
.endproc

.proc @read_ptr (%src: ptr) : ptr, nounwind, noinline
entry:
    %v = load.ptr %src, align 8
    ret %v
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = alloca.ptr 8, align 8
    %b = alloca.ptr 8, align 8
    %tok = stacksave
    %dyn = alloca_dyn 64, align 16
    store.i32 42, %dyn, align 4
    %v = load.i32 %dyn, align 4
    ; Pre-initialize %a with i64 so safe_no_pad sees written[a] == 0xff,
    ; then overwrite via an escaped callee with a stacksave pointer token.
    store.i64 0, %a, align 8
    call @write_ptr(%a, %tok)
    memcpy %b, %a, 8, align 8
    %tok2 = call @read_ptr(%b)
    stackrestore %tok2
    ret %v
.endproc
