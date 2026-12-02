target "powerpc64le-unknown-elf"

func @id64(%x: i64) -> i64 cc "c" nounwind { .entry: ret %x }

export func @main() -> i32 cc "c" nounwind {
.entry:
    %a = call @id64(-9223372036854775808)
    %b = call @id64(-1)
    %q = div_s.i64 %a, %b
    %z = trunc.i32 %q
    ret %z
}
