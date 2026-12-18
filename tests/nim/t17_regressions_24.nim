# Comprehensive differential regression tests for Nim 2.4.4 -> PIR v1.0.0 fixes.
import std/[bitops, deques, strutils, endians]
import io as user_io

# ---------------------------------------------------------------------------
# 1. nkWhenStmt (`when nimvm:`) + bitops builtins + deques + $seq/$obj/formatFloat
# ---------------------------------------------------------------------------
proc testWhenAndBitops(): string =
  var tag = ""
  when nimvm:
    tag = "vm"
  else:
    tag = "rt"
  var exprTag = 0
  when nimvm:
    exprTag = 111
  else:
    exprTag = 222

  let pc32 = countSetBits(0xF0F0'u32)
  let pc64 = countSetBits(0x123456789ABCDEF0'u64)
  let clz32 = countLeadingZeroBits(0x00100000'u32)
  let clz64 = countLeadingZeroBits(0x0001000000000000'u64)
  let ctz32 = countTrailingZeroBits(0x00100000'u32)
  let ctz64 = countTrailingZeroBits(0x0008000000000000'u64)
  let par = parityBits(0x7'u32)
  let fsb = firstSetBit(0x10'u32)
  let rl = rotateLeftBits(0x80000001'u32, 1)
  let rr = rotateRightBits(0x80000001'u32, 1)
  var bs16in: uint16 = 0x1234'u16
  var bs16out: uint16 = 0
  swapEndian16(addr bs16out, addr bs16in)
  var bs32in: uint32 = 0x12345678'u32
  var bs32out: uint32 = 0
  swapEndian32(addr bs32out, addr bs32in)
  var bs64in: uint64 = 0x0102030405060708'u64
  var bs64out: uint64 = 0
  swapEndian64(addr bs64out, addr bs64in)

  var dq = initDeque[int]()
  dq.addLast(10)
  dq.addLast(20)
  dq.addFirst(5)
  let dqSum = dq.popFirst() * 100 + dq.popLast() * 10 + dq.popFirst()

  let seqStr = $(@[1, 2, 3])
  let fltStr = formatFloat(3.14159, ffDecimal, 3)

  result = tag & ":" & $exprTag & ":" & $pc32 & "," & $pc64 & "," &
           $clz32 & "," & $clz64 & "," & $ctz32 & "," & $ctz64 & "," &
           $par & "," & $fsb & "," & $rl & "," & $rr & ":" &
           $bs16out & "," & $bs32out & "," & $bs64out & ":" & $dqSum & ":" &
           seqStr & ":" & fltStr

# ---------------------------------------------------------------------------
# 2. Deep-copy aggregates containing string or seq (value semantics, no UAF)
# ---------------------------------------------------------------------------
type
  Box = object
    name: string
    nums: seq[int]

  Tree = object
    label: string
    kids: seq[Tree]

  VarKind = enum
    vkInt, vkStr

  VarBox = object
    case kind: VarKind
    of vkInt:
      ival: int
    of vkStr:
      sval: string

proc testDeepCopy(): string =
  # Object with string + seq
  var b1 = Box(name: "orig", nums: @[1, 2, 3])
  var b2 = b1
  for i in 0..30:
    b1.name.add('x')
    b1.nums.add(i)
  b1.name[0] = 'Z'
  b1.nums[0] = 999

  # Tuple with string + seq
  var t1 = ("alpha", @["one", "two"])
  var t2 = t1
  for i in 0..20:
    t1[0].add('!')
    t1[1].add("more")
  t1[1][0].add("_mut")

  # Array of strings -> copy & mArrToSeq
  var arr1: array[2, string] = ["aa", "bb"]
  var arr2 = arr1
  var seqFromArr = @arr1
  for i in 0..20:
    arr1[0].add('q')
    arr1[1].add('w')

  # seq[string] slice & concat
  var ss1 = @["s0", "s1", "s2", "s3"]
  var ssSlice = ss1[1..2]
  var ssCat = ss1 & @["s4"]
  for i in 0..20:
    ss1[1].add('m')
    ss1[2].add('n')

  # Recursive value type
  var tr1 = Tree(label: "root", kids: @[Tree(label: "child", kids: @[])])
  var tr2 = tr1
  for i in 0..20:
    tr1.label.add('r')
    tr1.kids[0].label.add('c')
    tr1.kids.add(Tree(label: "extra", kids: @[]))

  # Variant object with string
  var vb1 = VarBox(kind: vkStr, sval: "vstr")
  var vb2 = vb1
  for i in 0..20:
    vb1.sval.add('v')

  result = b2.name & ":" & $b2.nums.len & ":" & $b2.nums[0] & "|" &
           t2[0] & ":" & t2[1][0] & ":" & $t2[1].len & "|" &
           arr2[0] & "," & seqFromArr[1] & "|" &
           ssSlice[0] & "," & ssSlice[1] & "," & ssCat[1] & "," & $ssCat.len & "|" &
           tr2.label & ":" & tr2.kids[0].label & ":" & $tr2.kids.len & "|" &
           vb2.sval

# ---------------------------------------------------------------------------
# 3. Exceptions: inner try/except in finally & raise inside except with finally
# ---------------------------------------------------------------------------
proc testExceptions(): string =
  var log = ""
  # 3a: inner try/except inside finally must not clobber outer propagating exception
  try:
    try:
      raise newException(ValueError, "outer_v")
    finally:
      log.add("F1;")
      try:
        raise newException(KeyError, "inner_k")
      except KeyError as ke:
        log.add("K:" & ke.msg & ";")
  except ValueError as ve:
    log.add("V:" & ve.msg & ";")

  # 3b: raising new exception inside except must still run finally
  try:
    try:
      raise newException(ValueError, "e1")
    except ValueError:
      log.add("C1;")
      raise newException(IOError, "from_except")
    finally:
      log.add("F2;")
  except IOError as ie:
    log.add("IO:" & ie.msg & ";")

  # 3c: bare reraise inside except must still run finally
  try:
    try:
      raise newException(ValueError, "reraised")
    except ValueError:
      log.add("C2;")
      raise
    finally:
      log.add("F3;")
  except ValueError as ve2:
    log.add("V2:" & ve2.msg)

  result = log

# ---------------------------------------------------------------------------
# 4. Local non-literal const (array, object, tuple, set)
# ---------------------------------------------------------------------------
type
  ConstRec = object
    x: int
    s: string

proc testLocalConsts(idx: int): string =
  const LocalArr = [10, 20, 30, 40]
  const LocalObj = ConstRec(x: 7, s: "crec")
  const LocalTup = (99, "ctup")
  const LocalSmallSet: set[0..7] = {1, 3, 5}
  const LocalCharSet = {'a', 'e', 'i', 'o', 'u'}
  let inS = if 3 in LocalSmallSet: 1 else: 0
  let inC = if 'e' in LocalCharSet and 'z' notin LocalCharSet: 1 else: 0
  result = $LocalArr[idx] & ":" & $LocalObj.x & ":" & LocalObj.s & ":" &
           $LocalTup[0] & ":" & LocalTup[1] & ":" & $inS & ":" & $inC

# ---------------------------------------------------------------------------
# 5. stdout.write / writeLine with multiple varargs
# ---------------------------------------------------------------------------
proc testMultiWrite() =
  stdout.write("multi_w=", 10, ",", "ok", "\n")
  stdout.writeLine("multi_wl=", 1, ":", "two", ":", true)

# ---------------------------------------------------------------------------
# 6. cast between scalar & aggregate and mismatched-width float <-> int
# ---------------------------------------------------------------------------
proc testCasts(): string =
  let u32: uint32 = 0x12345678'u32
  let bytes = cast[array[4, uint8]](u32)
  let back = cast[uint32](bytes)
  let f1 = cast[float32](0x3F800000'u32)
  let bits64 = cast[uint64](f1)
  let fBack = cast[float32](bits64)
  result = $bytes[0] & "," & $bytes[3] & ":" & $back & ":" &
           $(int(f1 * 10.0'f32)) & ":" & $(bits64 and 0xFFFFFFFF'u64) & ":" &
           $(int(fBack * 10.0'f32))

# ---------------------------------------------------------------------------
# 7. {.packed.} object layout + m_type RTTI init on default(T) / sret result
# ---------------------------------------------------------------------------
type
  PackedRec {.packed.} = object
    tag: uint8
    val: int64
    flag: uint8
    val2: int32

  Animal = object of RootObj
    age: int

  Dog = object of Animal
    bark: int

  Kennel = object
    lead: Dog
    pack: array[2, Dog]

proc makeDefaultDog(): Dog =
  discard

proc testPackedAndRtti(): string =
  var p = PackedRec(tag: 5'u8, val: 0x1122334455667788'i64, flag: 9'u8, val2: -42'i32)
  p.val += 2
  p.val2 += 100
  let d1 = default(Dog)
  let d2 = makeDefaultDog()
  let k = default(Kennel)
  let ok1 = (d1 of Dog) and (d1 of Animal)
  let ok2 = (d2 of Dog) and (d2 of Animal)
  let ok3 = (k.lead of Dog) and (k.pack[1] of Dog)
  result = $sizeof(PackedRec) & ":" & $p.tag & ":" & $p.val & ":" & $p.flag & ":" &
           $p.val2 & ":" & $ok1 & ":" & $ok2 & ":" & $ok3

# ---------------------------------------------------------------------------
# 8. exportc / importc C ABI: byval + consistent retbuf + $1 substitution
# ---------------------------------------------------------------------------
type
  Pair = object
    a, b: int64

proc cAddPair(x, y: Pair): Pair {.exportc: "reg_c_add_pair", cdecl.} =
  Pair(a: x.a + y.a, b: x.b + y.b)

proc nimSwapPair(x: Pair): Pair {.exportc: "reg_nim_$1".} =
  Pair(a: x.b, b: x.a)

proc testCAbi(): string =
  let p1 = Pair(a: 3, b: 4)
  let p2 = Pair(a: 10, b: 20)
  let d1 = cAddPair(p1, p2)
  var fpC: proc(x, y: Pair): Pair {.cdecl.} = cAddPair
  let i1 = fpC(p1, p2)
  let d2 = nimSwapPair(p1)
  var fpN: proc(x: Pair): Pair = nimSwapPair
  let i2 = fpN(p2)
  result = $d1.a & "," & $d1.b & ":" & $i1.a & "," & $i1.b & ":" &
           $d2.a & "," & $d2.b & ":" & $i2.a & "," & $i2.b

# ---------------------------------------------------------------------------
# 9. var x {.global.} = init inside a proc (init-once guard)
# ---------------------------------------------------------------------------
var gInitRuns = 0
proc computeGlobalSeed(): int =
  inc gInitRuns
  result = 100

proc nextGlobalVal(): int =
  var counter {.global.} = computeGlobalSeed()
  inc counter
  result = counter

proc testProcGlobal(): string =
  let a = nextGlobalVal()
  let b = nextGlobalVal()
  let c = nextGlobalVal()
  result = $a & "," & $b & "," & $c & ":inits=" & $gInitRuns

# ---------------------------------------------------------------------------
# 10. User module named `io.nim` (must NOT be skipped as system module!)
# ---------------------------------------------------------------------------
proc testUserIoMod(): string =
  let a = user_io.userIoInitFlag
  let b = user_io.userIoAdd(23)
  result = $a & ":" & $b

# ---------------------------------------------------------------------------
# 11. Sunk string literal passed to `var openArray[char]` (no SIGBUS!)
# ---------------------------------------------------------------------------
proc mutateChars(buf: var openArray[char]) =
  if buf.len > 0:
    buf[0] = 'X'
    buf[^1] = '!'

proc testMutOpenArrayStr(): string =
  var s1 = "hello"
  mutateChars(s1)
  var s2 = "abcdef"
  mutateChars(s2.toOpenArray(1, 4))
  result = s1 & ":" & s2

# ---------------------------------------------------------------------------
# 12. Edge cases: $refObj, closure-lifted nkVarTuple, 0-byte mem ops,
#     string slice -> openArray[char], and closure iterators
# ---------------------------------------------------------------------------
type
  NodeObj = object
    id: int
    tag: string
  Node = ref NodeObj

proc `$`(n: Node): string =
  if n == nil: "nil"
  else: "Node(" & $n.id & "," & n.tag & ")"

proc sumChars(a: openArray[char]): int =
  for c in a:
    result += ord(c)

proc makeTuplePair(k: int): (int, int) =
  (k + 1, k + 2)

proc testClosureVarTuple(k: int): int =
  let (a, b) = makeTuplePair(k)
  let fn = proc(m: int): int = a * m + b
  result = fn(10)

iterator countCl(lo, hi: int): int {.closure.} =
  var cur = lo
  while cur <= hi:
    yield cur
    inc cur

proc testEdgeCases(): string =
  # $refObj and $obj and $cstring
  var nd = Node(id: 7, tag: "ok")
  let refStr = $nd
  let objStr = $(nd[])
  var nilNd: Node = nil
  let nilStr = $nilNd
  let cs: cstring = "cstr_ok"
  let csStr = $cs

  # 0-byte mem ops with nil pointers (must not UB/crash)
  copyMem(nil, nil, 0)
  moveMem(nil, nil, 0)
  zeroMem(nil, 0)
  let eqZ = equalMem(nil, nil, 0)
  var nonEmpty = @[1, 2, 3]
  let emptySlice = nonEmpty[1..0]
  var emptySeq: seq[int] = @[]
  let emptyFromOA = @(emptySeq.toOpenArray(0, -1))

  # string slice -> openArray[char]
  let word = "ABCDE"
  let oaSum = sumChars(word.toOpenArray(1, 3))

  # closure-lifted nkVarTuple
  let clTup = testClosureVarTuple(5)

  # closure iterator + finished()
  var it = countCl
  var iterVals: seq[int] = @[]
  while true:
    let v = it(3, 6)
    if finished(it): break
    iterVals.add(v)

  result = refStr & "|" & objStr & "|" & nilStr & "|" & csStr & "|" &
           $eqZ & ":" & $emptySlice.len & ":" & $emptyFromOA.len & "|" &
           $oaSum & "|" & $clTup & "|" & $iterVals

echo "1_when_bitops=", testWhenAndBitops()
echo "2_deepcopy=", testDeepCopy()
echo "3_exc=", testExceptions()
echo "4_lconst=", testLocalConsts(2), ",", testLocalConsts(0)
testMultiWrite()
echo "6_casts=", testCasts()
echo "7_packed_rtti=", testPackedAndRtti()
echo "8_cabi=", testCAbi()
echo "9_procglob=", testProcGlobal()
echo "10_userio=", testUserIoMod()
echo "11_mutoa=", testMutOpenArrayStr()
echo "12_edges=", testEdgeCases()
