# Test 11: Closures capturing outer locals (read & mutated), proc pointers,
# higher-order procs, and inline iterators.

proc applyTwice(f: proc (x: int): int; v: int): int =
  f(f(v))

proc addThree(x: int): int = x + 3

proc makeAdder(base: int): proc (x: int): int =
  result = proc (x: int): int =
    base + x

proc makeCounter(start: int): proc (): int =
  var n = start
  result = proc (): int =
    inc(n)
    return n

iterator evens(lo, hi: int): int =
  var i = lo
  while i <= hi:
    if i mod 2 == 0:
      yield i
    inc(i)

# Direct proc pointer (converted to closure or nimcall)
let fnPtr: proc (x: int): int {.nimcall.} = addThree
echo "fnptr=", fnPtr(10)
echo "twice=", applyTwice(addThree, 10)

# Capturing closure (immutable capture)
let add10 = makeAdder(10)
let add25 = makeAdder(25)
echo "adder=", add10(7), ",", add25(7), ",", applyTwice(add10, 5)

# Capturing closure with mutable state
let c1 = makeCounter(0)
let c2 = makeCounter(100)
echo "c1=", c1(), ",", c1(), ",", c1()
echo "c2=", c2(), ",", c2()
echo "c1_again=", c1()

# Inline iterator
var evSum = 0
for e in evens(1, 10):
  evSum += e
echo "evens=", evSum
