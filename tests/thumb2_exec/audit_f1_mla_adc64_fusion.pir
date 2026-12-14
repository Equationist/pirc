// Regression: Thumb-2 MLA/MLS fusion (Pass 2b) must check !c->inst_fused[iid]
// so an add already fused into 64-bit adds+adc (Pass 2a.5) does not mark its
// mul operand fused/deleted (reproduces Cortex-M4 14_spec_x264 checksum bug).

func @step64(%acc: i64, %x: i32) -> i64 noinline {
.entry:
    %p = mul.i64 %acc, 131 [wrap]
    %xe = zext.i64 %x
    %r = add.i64 %p, %xe [wrap]
    ret %r
}

export func @main() -> i32 cc "c" {
.entry:
    jmp .loop(0, 0)

.loop(%i: i32, %acc: i64):
    %done = cmp_ge_s.i32 %i, 12
    br %done, .exit, .body

.body:
    %x = mul.i32 %i, 17 [wrap]
    %x2 = add.i32 %x, 5 [wrap]
    %acc2 = call @step64(%acc, %x2)
    %i2 = add.i32 %i, 1 [wrap]
    jmp .loop(%i2, %acc2)

.exit:
    %hi = shr.i64 %acc, 32 [mask]
    %hi32 = trunc.i32 %hi
    %lo32 = trunc.i32 %acc
    %mix = xor.i32 %hi32, %lo32
    %retv = and.i32 %mix, 127
    ret %retv
}
