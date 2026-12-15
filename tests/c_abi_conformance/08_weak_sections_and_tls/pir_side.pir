.target "aarch64-apple-darwin"

.rodata export @pir_reg_1, section "__DATA,__pir_reg", align 8
    .bytes 1, 0, 254, 202, 0, 0, 0, 0
.enddata
.rodata export @pir_reg_2, section "__DATA,__pir_reg", align 8
    .bytes 2, 0, 254, 202, 0, 0, 0, 0
.enddata
.tls @pir_tls_slot, i64, align 8
    .i64 123
.enddata

.proc weak @weak_overridden_by_c () : i32, cc "c", nounwind
entry:
    ret 11
.endproc

.proc weak @weak_only_in_pir () : i32, cc "c", nounwind
entry:
    ret 33
.endproc

.proc weak @weak_both_sides () : i32, cc "c", nounwind
entry:
    ret 55
.endproc

.proc export @pir_tls_get () : i64, cc "c", nounwind
entry:
    %p = addr @pir_tls_slot
    %v = load.i64 %p, align 8
    ret %v
.endproc

.proc export @pir_tls_set (%v: i64) : void, cc "c", nounwind
entry:
    %p = addr @pir_tls_slot
    store.i64 %v, %p, align 8
    ret
.endproc
