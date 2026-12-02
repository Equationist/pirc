// MODE: HIR
// Regression for LOW-11 (i32 div_s/rem_s [wrap] narrowing clears PIR_FLAG_WRAP)
// and LOW-14 (bitcast between f16 and ptr on 16-bit targets uses ptrtoint/inttoptr).
// EXPECT_LIR_CONTAINS: div_u.i16
// EXPECT_LIR_CONTAINS: rem_u.i16
// EXPECT_LIR_CONTAINS: ptrtoint.i16
// EXPECT_LIR_CONTAINS: inttoptr.ptr
// EXPECT_LIR_FORBIDS: f16
target "avr-unknown-elf"

export func @test_div_wrap(%a: i16, %b: i16) -> i32 nounwind {
.entry:
    %az = zext.i32 %a
    %bz = zext.i32 %b
    %q = div_s.i32 %az, %bz [wrap]
    %r = rem_s.i32 %az, %bz [wrap]
    %s = add.i32 %q, %r [wrap]
    ret %s
}

export func @test_f16_ptr_cast(%p: ptr) -> ptr nounwind {
.entry:
    %h = bitcast.f16 %p
    %p2 = bitcast.ptr %h
    ret %p2
}
