# Test 04: Procs, funcs, var parameters, implicit result, default arguments,
# overloading, recursion, mutual recursion, and defer.

proc fib(n: int): int =
  if n <= 1: return n
  result = fib(n - 1) + fib(n - 2)

proc isOdd(n: int): bool

proc isEven(n: int): bool =
  if n == 0: return true
  return isOdd(n - 1)

proc isOdd(n: int): bool =
  if n == 0: return false
  return isEven(n - 1)

proc swapInt(a, b: var int) =
  let tmp = a
  a = b
  b = tmp

proc addScaled(x: int; scale: int = 2; bias: int = 1): int =
  result = x * scale + bias

proc describe(v: int): string = "int:" & $v
proc describe(v: bool): string = "bool:" & $v
proc describe(v: string): string = "str:" & v

func square(n: int): int = n * n

proc testDefer(early: bool): int =
  echo "defer_enter"
  defer:
    echo "defer_cleanup"
  if early:
    echo "defer_early"
    return 10
  echo "defer_normal"
  return 20

echo "fib=", fib(12)
echo "mutual=", isEven(10), ",", isOdd(10), ",", isEven(7), ",", isOdd(7)

var p = 11
var q = 29
swapInt(p, q)
echo "swap=", p, ",", q

echo "def=", addScaled(5), ",", addScaled(5, 3), ",", addScaled(5, 3, 7)
echo "ovl=", describe(42), "|", describe(true), "|", describe("hi")
echo "sq=", square(9)
echo "d1=", testDefer(true)
echo "d2=", testDefer(false)
