# Test 15: Multi-module import, cross-module types, procs, and module init order.
import nim_helper

let v1 = Vec2(x: 3, y: 4)
let v2 = Vec2(x: 5, y: 12)
let v3 = vecAdd(v1, v2)

echo "init=", helperInitCount
echo "add=", v3.x, ",", v3.y
echo "dot=", vecDot(v1, v2)
echo "fact6=", factorial(6)
