target "powerpc64le-unknown-elf"

func @id32(%x: i32) -> i32 cc "c" nounwind { .entry: ret %x }

export func @main() -> i32 cc "c" nounwind {
.entry:
    %a = call @id32(2147483647)
    %b = call @id32(1)
    %r = add.i32 %a, %b [trap_s]
    ret %r
}
