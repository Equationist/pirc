; Secondary UEFI test: exercises EfiMain default entry discovery + --gc-sections.
.sig @EfiOutputString (ptr, ptr) : i64, cc "c"
.sig @EfiResetSystem (i32, i64, i64, ptr) : void, cc "c"

.rodata @msg_u16, align 2
    .i16 69, 70, 73, 95, 77, 65, 73, 78, 95, 79, 75, 13, 10, 0
.enddata

.proc @dead_unused_fn (%x: i64) : i64, noinline, nounwind
entry:
    %r = mul.i64 %x, 99
    ret %r
.endproc

.proc export @EfiMain (%img_handle: ptr, %sys_table: ptr) : i64, cc "c", nounwind
entry:
    %con_slot = ptr_add.i64 %sys_table, 64
    %con_out = load.ptr %con_slot, align 8
    %out_slot = ptr_add.i64 %con_out, 8
    %out_fn = load.ptr %out_slot, align 8
    %msg = addr @msg_u16
    %_st = call_indirect @EfiOutputString, %out_fn(%con_out, %msg)

    %rs_slot = ptr_add.i64 %sys_table, 88
    %rs = load.ptr %rs_slot, align 8
    %rst_slot = ptr_add.i64 %rs, 104
    %rst_fn = load.ptr %rst_slot, align 8
    %null_p = const.ptr 0
    call_indirect @EfiResetSystem, %rst_fn(2, 0, 0, %null_p)
    ret 0
.endproc
