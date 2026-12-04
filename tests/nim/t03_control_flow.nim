# Test 03: Control flow - if/elif/else stmt & expr, when, case (int/char/range/string),
# while, for ranges, block/break/continue, short-circuit logic.

proc classify(n: int): string =
  if n < 0:
    result = "neg"
  elif n == 0:
    result = "zero"
  elif n < 10:
    result = "small"
  else:
    result = "large"

echo classify(-3), ",", classify(0), ",", classify(7), ",", classify(99)

# if-expression
let x = 12
let tag = if x mod 2 == 0: "even" else: "odd"
echo "tag=", tag

# case on int & ranges
proc grade(score: int): char =
  case score
  of 90..100: result = 'A'
  of 80..89: result = 'B'
  of 70..79: result = 'C'
  of 60..69: result = 'D'
  else: result = 'F'

echo "grades=", grade(95), grade(82), grade(70), grade(61), grade(40)

# case on string
proc dayNum(d: string): int =
  case d
  of "mon": 1
  of "tue": 2
  of "wed", "thu": 34
  else: 0

echo "days=", dayNum("mon"), ",", dayNum("tue"), ",", dayNum("thu"), ",", dayNum("sun")

# while, for, countdown, continue, break, labeled block
var sum = 0
for i in 1..10:
  if i mod 2 == 0: continue
  sum += i
echo "oddsum=", sum

var cdSum = 0
for i in countdown(5, 1):
  cdSum = cdSum * 10 + i
echo "countdown=", cdSum

var found = -1
block outer:
  for i in 0..<5:
    for j in 0..<5:
      if i * 10 + j == 23:
        found = i * 100 + j
        break outer
echo "found=", found

# short-circuit evaluation
var sideEffects = 0
proc bump(ret: bool): bool =
  inc(sideEffects)
  return ret

let r1 = false and bump(true)
let r2 = true or bump(false)
let r3 = true and bump(true)
echo "sc=", r1, ",", r2, ",", r3, ",eff=", sideEffects

when sizeof(int) == 8:
  echo "when=64bit"
else:
  echo "when=other"
