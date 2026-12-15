; PIR v1.0.0 spec audit conformance round-trip test:
; .target "generic", null: ptr / null: ptr(N), ptrtoint/addrspacecast typed immediates,
; -nan, .i128 data item, [unsafe_s, unsafe_u], .dbg_derived base=void, optional link,
; empty .dbg_proc_type params=(), and typed immediate in .dbg_value.

.target "generic"
.file 0, "spec_audit.c"

.dbg_cu        !cu0, producer="pirc 1.0.0", lang="c", dir="/src", opt=0
.dbg_base      !t_i32, name="i32", bits=32, enc=signed
.dbg_derived   !t_voidp, kind=ptr, base=void, bits=64
.dbg_proc_type !t_voidfn, ret=void, params=()
.dbg_proc      !sp0, name="spec_audit", file=0, line=1, type=!t_voidfn, scope=!cu0
.dbg_var       !v0, name="k", type=!t_i32, file=0, line=2, scope=!sp0

.rodata @wide_const, align 16
    .i128 0x0123456789abcdef0123456789abcdef
.enddata

.rodata @fmt, align 1
    .bytes "%p\n", 0
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc export @spec_audit () : void, cc "c", !dbg !sp0
entry:
    .loc 0, 2, 5, scope !sp0
    .dbg_value !v0, 42: i32
    %p0 = ptrtoint.i64 null: ptr
    %p1 = ptrtoint.i64 0: ptr(1)
    %a0 = addrspacecast.ptr 0: ptr(1)
    %a1 = addrspacecast.ptr(1) null: ptr
    %nf = const.f64 -nan
    %s  = add.i64 %p0, %p1 [unsafe_s, unsafe_u]
    %n  = call @printf(@fmt, null: ptr)
    ret
.endproc
