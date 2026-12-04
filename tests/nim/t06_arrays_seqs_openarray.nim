# Test 06: Fixed arrays (0-based & non-zero base), seq[T], @[], newSeq,
# add, setLen, openArray[T], toOpenArray, and value semantics.

proc sumOpen(xs: openArray[int]): int =
  for x in xs:
    result += x

proc scaleInPlace(xs: var openArray[int]; factor: int) =
  for i in 0..<xs.len:
    xs[i] = xs[i] * factor

# Fixed 0-based array
var a: array[5, int] = [10, 20, 30, 40, 50]
echo "arr_len=", a.len, " low=", low(a), " high=", high(a)
echo "arr_sum=", sumOpen(a)
scaleInPlace(a, 2)
echo "arr_scaled=", a[0], ",", a[2], ",", a[4]

# Non-zero base array
var shifted: array[3..6, int] = [300, 400, 500, 600]
echo "shifted=", low(shifted), "..", high(shifted), " val=", shifted[3], ",", shifted[6]

# Seq literal, add, setLen, value copy
var s = @[1, 2, 3]
s.add(4)
s.add(5)
echo "seq_len=", s.len, " sum=", sumOpen(s)

var sCopy = s
sCopy[0] = 999
echo "seq_valsem=", s[0], ",", sCopy[0]

var ns = newSeq[int](4)
for i in 0..<ns.len:
  ns[i] = (i + 1) * 11
ns.setLen(6)
ns[4] = 55
ns[5] = 66
echo "newseq=", ns.len, " sum=", sumOpen(ns)

# toOpenArray sub-slice
echo "toa=", sumOpen(toOpenArray(ns, 1, 4))

# seq concatenation & slice
let comb = @[10, 20] & @[30, 40, 50]
echo "comb=", comb.len, " ", comb[0], ",", comb[4]
let sl = comb[1..3]
echo "slice=", sl.len, " ", sl[0], ",", sl[1], ",", sl[2]
