# Regression tests for pre-release nim-pir fixes

type
  Pair = object
    a, b: int64

  SignedEnum = enum
    seNeg = -2
    seZero = 0
    sePos = 3

  SmallSet = set[0..7]

# 1.10: exportc aggregate-returning proc
proc makePair(x, y: int64): Pair {.exportc: "audit_nim_make_pair", cdecl.} =
  Pair(a: x + 1, b: y * 2)

# 1.8: ensureMove
proc testEnsureMove(): int64 =
  var s = @[10'i64, 20, 30]
  let t = ensureMove(s)
  result = t[0] + t[1] + t[2]

# 1.9: self-copy of seq
proc testSelfSeqCopy(): int64 =
  var s = @[1'i64, 2, 3, 4]
  s = s
  result = s[0] + s[1] + s[2] + s[3]

# 1.11: break & continue out of try/finally + verify exc stack intact
proc testBreakContinueTry(): int =
  var finCount = 0
  var sum = 0
  for i in 0..5:
    try:
      if i == 2:
        continue
      if i == 4:
        break
      sum += i
    finally:
      inc finCount
  # Verify exception stack is clean by raising & catching after the loop
  var caught = 0
  try:
    raise newException(ValueError, "ok")
  except ValueError:
    caught = 1
  result = sum * 100 + finCount * 10 + caught

# P2: return inside finally (must not infinite-loop codegen)
proc testReturnInFinally(): int =
  try:
    return 10
  finally:
    return 42

# P2: multi-type except E1, E2 and except E as e:
proc testMultiExcept(which: int): string =
  try:
    if which == 1:
      raise newException(ValueError, "val_err")
    else:
      raise newException(IOError, "io_err")
  except ValueError, IOError:
    result = getCurrentExceptionMsg()

proc testExceptAs(): string =
  try:
    raise newException(ValueError, "as_err")
  except ValueError as e:
    result = e.msg

# 1.26 & 1.27: small set card + bounds-checked in/incl/excl
proc testSmallSet(): int =
  var s: SmallSet = {1, 3, 5}
  incl(s, 6)
  excl(s, 3)
  let c = card(s)
  var neg = -1
  var big = 100
  {.push rangeChecks: off.}
  let inNeg = neg in s
  let inBig = big in s
  {.pop.}
  let inOk = 5 in s
  result = c * 100 + (if inNeg: 10 else: 0) + (if inBig: 20 else: 0) + (if inOk: 1 else: 0)

# 1.28: closure equality with nil and differing environments
proc makeAdder(k: int): proc(x: int): int =
  result = proc(x: int): int = x + k

proc testClosureEq(): int =
  var f1 = makeAdder(1)
  var f2 = makeAdder(2)
  var fNil: proc(x: int): int = nil
  let a = if fNil == nil: 1 else: 0
  let b = if f1 == nil: 1 else: 0
  let c = if f1 == f1: 1 else: 0
  let d = if f1 == f2: 1 else: 0
  result = a * 1000 + b * 100 + c * 10 + d

# 1.29: indirect call passing plain proc to closure param
proc addTen(x: int): int = x + 10
proc applyClosure(f: proc(x: int): int, v: int): int = f(v)

proc testIndirectClosureWrap(): int =
  var caller: proc(f: proc(x: int): int, v: int): int = applyClosure
  result = caller(addTen, 32)

# 1.30: mutating a sunk string literal
proc testMutSunkStr(): string =
  var s: string
  s = "hello"
  s[0] = 'H'
  s[4] = '!'
  result = s

# 1.31: user-defined write proc not intercepted
type MyBuf = object
  acc: int

proc write(b: var MyBuf, x: int) =
  b.acc += x

proc testUserWrite(): int =
  var b = MyBuf(acc: 5)
  b.write(37)
  result = b.acc

proc sumOA(a: openArray[int]): int =
  result = 0
  for x in a:
    result += x

# P2: signed enum, uint64 range, offset array slice / toOpenArray
proc testExtras(): int =
  var e = seNeg
  let eOk = if ord(e) < 0: 1 else: 0
  var u: uint64 = 0x8000000000000005'u64
  var uHit = 0
  case u
  of 0x8000000000000000'u64 .. 0x8000000000000010'u64:
    uHit = 1
  else:
    uHit = 0
  var arr: array[2..5, int] = [10, 20, 30, 40]
  let s1 = sumOA(toOpenArray(arr, 3, 4))
  let s2 = sumOA(toOpenArray(arr, 4, 3))
  result = eOk * 1000 + uHit * 100 + s1 + s2

let p = makePair(10, 20)
echo "pair=", p.a, ",", p.b
echo "move=", testEnsureMove()
echo "selfseq=", testSelfSeqCopy()
echo "trybc=", testBreakContinueTry()
echo "retfin=", testReturnInFinally()
echo "multiex=", testMultiExcept(1), ",", testMultiExcept(2), ",", testExceptAs()
echo "set=", testSmallSet()
echo "cleq=", testClosureEq()
echo "wrap=", testIndirectClosureWrap()
echo "mutstr=", testMutSunkStr()
echo "uwrite=", testUserWrite()
echo "extras=", testExtras()
stdout.writeLine("stdout_ok")
