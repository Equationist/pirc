// Regression C1/D3: AVR PROGMEM (addrspace(1)) with pointer relocations must stay read-only
// (.progmem.data SHF_ALLOC without SHF_WRITE) and function aliases in global tables must emit
// word-address R_AVR_16_PM / pm() relocations.
target "aarch64-apple-darwin"

@g_str    = data addrspace(1) align 2 { i8 42, i8 0 }
@g_pm_tbl = data addrspace(1) align 2 { ptr @g_str }
@fn_alias = alias @target_fn
@g_fn_tbl = data align 8 { ptr @fn_alias }

sig @FnSig = (i32) -> i32 cc "c"

func @target_fn(%x: i32) -> i32 cc "c" nounwind noinline {
.entry:
    %r = add.i32 %x, 10 [wrap]
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %tp = addr @g_fn_tbl
    %fp = load.ptr %tp, align 8
    %rv = call_indirect @FnSig, %fp(32)
    ret %rv
}
