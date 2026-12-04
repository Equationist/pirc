# Test 10: Generics (procs and types), templates, and compile-time static eval.

type
  Pair[A, B] = object
    first: A
    second: B

proc makePair[A, B](a: A; b: B): Pair[A, B] =
  Pair[A, B](first: a, second: b)

proc clampVal[T](x, lo, hi: T): T =
  if x < lo: lo
  elif x > hi: hi
  else: x

proc sumSlice[T](xs: openArray[T]): T =
  var acc: T = default(T)
  for v in xs:
    acc += v
  result = acc

template withDouble(x: untyped; body: untyped) =
  block:
    let it {.inject.} = (x) * 2
    body

proc factCt(n: int): int =
  result = 1
  for i in 2..n:
    result *= i

const fact8 = factCt(8)

let p1 = makePair(10, "ten")
let p2 = makePair(true, 99)
echo "pair1=", p1.first, ":", p1.second
echo "pair2=", p2.first, ":", p2.second

echo "clamp=", clampVal(-5, 0, 10), ",", clampVal(5, 0, 10), ",", clampVal(42, 0, 10)
echo "sumI=", sumSlice([1, 2, 3, 4, 5])
echo "sumF=", int(sumSlice([1.5, 2.5, 3.0]) * 10.0)

withDouble(21):
  echo "tmpl=", it

echo "const_fact8=", fact8
