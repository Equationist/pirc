; MODE: HIR
; Regression (pre-release A1): bare null in fixed ptr(N) & variadic calls,
; ptr(N) propagation across branch args, explicit copy.ptr(N), .ptr integer addr,
; ptrtoint/addrspacecast typed immediates, and alloca_dyn with optional type tag.
.target "x86_64-unknown-linux-gnu"

.type @Pair, struct
    .field i32
    .field i32
.endtype

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.rodata @fmt, align 1
    .bytes "%p\n", 0
.enddata

.rodata @rom_pair, @Pair, addrspace 1, align 4
    .i32 10
    .i32 20
.enddata

.rodata @mmio_ptr, ptr, align 8
    .ptr 0x1000
.enddata

.proc @take_rom (%p: ptr(1)) : i32
entry:
    %is_null = cmp_eq.ptr(1) %p, null
    br %is_null, ret0, load_it
ret0:
    ret 0
load_it:
    %v = load.i32 %p, align 4
    ret %v
.endproc

.proc export @test_all (%cond: i8) : i32
entry:
    %base = addr @rom_pair
    %f1   = field_ptr @Pair, %base, 1
    %f1c  = copy.ptr(1) %f1
    %p1   = ptr_add.i64 %f1c, 0
    %dyn1 = alloca_dyn 16, align 8
    %dyn2 = alloca_dyn 32: i32, align 8
    %pi   = ptrtoint.i64 0: ptr
    %ac   = addrspacecast.ptr 0: ptr(1)
    %r0   = call @take_rom(null)
    %r1   = call @printf(@fmt, null)
    br %cond, join(%p1), join(%f1)
join (%rp: ptr(1)):
    %r2 = call @take_rom(%rp)
    %s  = add.i32 %r0, %r2
    ret %s
.endproc
