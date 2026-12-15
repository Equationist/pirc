; V1-M2 roundtrip test: omitted target header, explicit layout(...), ZSTs,
; iptr, f16 (with f16:0x... bit literals), ptr<N>, addrspace(N), addrspacecast.

.type @Empty, struct
.endtype
.type @ZeroArr, array, 0, i32
.type @Pad4, layout, size 4, align 1
.endtype
.type @Custom, layout, size 16, align 8
    .at 0, i8
    .at 4, f16
    .at 8, iptr
.endtype
.type @MemLay, layout, size 2, align 1, memory
    .at 0, i16
.endtype

.rodata @g_empty, @Empty
.enddata
.rodata @g_half, f16, align 2
    .f16 f16:0x3c00
.enddata
.rodata @g_nan16, f16, align 2
    .f16 f16:0x7e01
.enddata
.rodata @g_rom, addrspace 1, align 2
    .i16 100, 200
    .f16 f16:0x4000
.enddata

.proc @zst_abi (%out: retbuf(@Empty), %in: byval(@Empty)) : void, cc "c", nounwind
entry:
    ret
.endproc

.proc @f16_ops (%a: f16, %b: f16) : f16, nounwind
entry:
    %s = fadd.f16 %a, %b
    %n = fneg.f16 %s
    %e = fpext.f32 %n
    %h = fptrunc.f16 %e
    ret %h
.endproc

.proc @rom_read (%idx: iptr) : i16, nounwind
entry:
    %base = addr @g_rom
    %off = shl.iptr %idx, 1
    %p = ptr_add.iptr %base, %off
    %v = load.i16 %p, align 2
    %flat = addrspacecast.ptr %p
    %pi = ptrtoint.iptr %flat
    %p2 = inttoptr.ptr(1) %pi
    %v2 = load.i16 %p2, align 2
    %sum = add.i16 %v, %v2
    ret %sum
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %e = alloca @Empty
    %z = alloca.ptr 0, align 8
    %c = alloca @Custom
    %pf = field_ptr @Custom, %c, 1
    store.f16 f16:0x3c00, %pf, align 2
    %r = call @rom_read(0)
    %r32 = sext.i32 %r
    ret %r32
.endproc
