# Test 02: Floating-point arithmetic, conversions, comparisons, and std/math.
import std/math

let a: float64 = 3.5
let b: float64 = 1.25
echo "fadd=", int((a + b) * 100.0)
echo "fsub=", int((a - b) * 100.0)
echo "fmul=", int((a * b) * 1000.0)
echo "fdiv=", int((a / b) * 100.0)
echo "fneg=", int((-a) * 10.0)

let f32a: float32 = 2.5'f32
let f32b: float32 = 4.0'f32
let f32c: float32 = f32a * f32b + 1.5'f32
echo "f32=", int(float64(f32c) * 10.0)

echo "fcmp=", a > b, " ", a < b, " ", a == 3.5, " ", b <= 1.25

echo "sqrt=", int(sqrt(2.0) * 10000.0)
echo "pow=", int(pow(2.0, 10.0))
echo "floor=", int(floor(3.9)), " ", int(floor(-3.1))
echo "ceil=", int(ceil(3.1)), " ", int(ceil(-3.9))
echo "sin=", int(sin(PI / 6.0) * 10000.0)
echo "cos=", int(cos(PI / 3.0) * 10000.0)
echo "hypot=", int(sqrt(3.0 * 3.0 + 4.0 * 4.0) * 100.0)
