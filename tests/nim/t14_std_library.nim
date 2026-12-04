# Test 14: Standard library modules (std/algorithm, std/strutils, std/math).
import std/[algorithm, strutils, math]

var nums = @[42, 7, 19, 3, 88, 12, 1]
nums.sort()
echo "sorted=", nums[0], ",", nums[1], ",", nums[2], ",", nums[3], ",", nums[4], ",", nums[5], ",", nums[6]

nums.reverse()
echo "rev0=", nums[0], " revLast=", nums[^1]

echo "upper=", toUpperAscii("hello Nim 2")
echo "lower=", toLowerAscii("HELLO Nim 2")
echo "strip=", strip("   trimmed   ")
echo "starts=", startsWith("foobar", "foo"), " ends=", endsWith("foobar", "bar")
echo "join=", join(["one", "two", "three"], "-")
echo "gcd=", gcd(48, 18), " lcm=", lcm(12, 18)
