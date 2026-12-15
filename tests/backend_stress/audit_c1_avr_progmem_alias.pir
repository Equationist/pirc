; Regression C1/D3: AVR PROGMEM (addrspace(1)) with pointer relocations must stay read-only
; (.progmem.data SHF_ALLOC without SHF_WRITE) and function aliases in global tables must emit
; word-address R_AVR_16_PM / pm() relocations.
.target "aarch64-apple-darwin"

.sig @FnSig (i32) : i32, cc "c"

.rodata @g_str, addrspace 1, align 2
    .i8 42, 0
.enddata
.rodata @g_pm_tbl, addrspace 1, align 2
    .ptr @g_str
.enddata
.rodata @g_fn_tbl, align 8
    .ptr @fn_alias
.enddata

.alias @fn_alias, @target_fn

.proc @target_fn (%x: i32) : i32, cc "c", nounwind, noinline
entry:
    %r = add.i32 %x, 10
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %tp = addr @g_fn_tbl
    %fp = load.ptr %tp, align 8
    %rv = call_indirect @FnSig, %fp(32)
    ret %rv
.endproc
