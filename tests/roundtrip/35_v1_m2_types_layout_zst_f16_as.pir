// V1-M2 roundtrip test: omitted target header, explicit layout(...), ZSTs,
// iptr, f16 (with f16:0x... bit literals), ptr<N>, addrspace(N), addrspacecast.

type @Empty = {}
type @ZeroArr = [0 x i32]
type @Pad4 = layout(size 4, align 1) {}
type @Custom = layout(size 16, align 8) { @0: i8, @4: f16, @8: iptr }
type @MemLay = layout(size 2, align 1) { @0: i16 }, memory

@g_empty = data @Empty = {}
@g_half = data f16 = f16:0x3c00, align 2
@g_nan16 = data f16 = f16:0x7e01, align 2
@g_rom = data addrspace(1) align 2 { i16 100, i16 200, f16:0x4000 }

func @zst_abi(%out: retbuf(@Empty), %in: byval(@Empty)) -> void cc "c" nounwind {
.entry:
    ret
}

func @f16_ops(%a: f16, %b: f16) -> f16 cc "internal" nounwind {
.entry:
    %s = fadd.f16 %a, %b
    %n = fneg.f16 %s
    %e = fpext.f32 %n
    %h = fptrunc.f16 %e
    ret %h
}

func @rom_read(%idx: iptr) -> i16 cc "internal" nounwind {
.entry:
    %base = addr @g_rom
    %off = shl.iptr %idx, 1
    %p = ptr_add.iptr %base, %off
    %v = load.i16 %p, align 2
    %flat = addrspacecast.ptr %p
    %pi = ptrtoint.iptr %flat
    %p2 = inttoptr.ptr<1> %pi
    %v2 = load.i16 %p2, align 2
    %sum = add.i16 %v, %v2 [wrap]
    ret %sum
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %e = alloca @Empty
    %z = alloca.ptr 0, align 8
    %c = alloca @Custom
    %pf = field_ptr @Custom, %c, 1
    store.f16 f16:0x3c00, %pf, align 2
    %r = call @rom_read(0)
    %r32 = sext.i32 %r
    ret %r32
}
