// MODE: HIR
// V1-M2: Passing ptr<1> to ptr<0> parameter without addrspacecast is rejected.
target "x86_64-unknown-linux-gnu"
@rom = data addrspace(1) i32 = 42, align 4
func @take_ram(%p: ptr) -> i32 {
.entry:
    %v = load.i32 %p, align 4
    ret %v
}
export func @f() -> i32 {
.entry:
    %p = addr @rom
    %r = call @take_ram(%p)
    ret %r
}
