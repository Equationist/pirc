# Test 01: Integer arithmetic, signed/unsigned, div/mod, shifts, bitwise, comparisons.

let a: int = 47
let b: int = 9
echo "add=", a + b
echo "sub=", a - b
echo "mul=", a * b
echo "div=", a div b
echo "mod=", a mod b

let neg: int = -47
echo "neg=", -a
echo "negdiv=", neg div b
echo "negmod=", neg mod b
echo "abs=", abs(neg)

let u1: uint32 = 3000000000'u32
let u2: uint32 = 1000000000'u32
echo "uadd=", u1 + u2
echo "usub=", u1 - u2
echo "udiv=", u1 div 3'u32
echo "umod=", u1 mod 7'u32
echo "ucmp=", u1 > u2, " ", u2 < u1

let x: int64 = 0x12345678'i64
let y: int64 = 0x0F0F0F0F'i64
echo "and=", x and y
echo "or=", x or y
echo "xor=", x xor y
echo "shl=", (1'i64 shl 20)
echo "shr=", (1048576'i64 shr 10)
echo "ashr=", ashr(-64'i64, 2)
echo "not8=", not 0x0F'u8

var c: int = 10
inc(c)
inc(c, 5)
dec(c, 3)
echo "incdec=", c

let s8: int8 = -100'i8
let s16: int16 = int16(s8) * 3'i16
let s32: int32 = int32(s16) + 1000'i32
echo "widen=", s8, " ", s16, " ", s32
echo "minmax=", min(42, 17), " ", max(-5, 19)
