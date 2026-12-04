# Test 05: Strings - literals, concatenation, add, indexing, slicing,
# comparisons, $, len, setLen, and mutation.

var s = "hello"
s.add(' ')
s.add("world")
echo "s=", s, " len=", s.len

let t = s & "!"
echo "t=", t, " eq=", (s == "hello world"), " lt=", ("apple" < "banana"), " le=", ("abc" <= "abc")

# Indexing & mutation (value semantics copy!)
var copyS = s
copyS[0] = 'H'
echo "orig=", s, " copy=", copyS

# Slicing & substr
echo "sub1=", s[0..4]
echo "sub2=", s[6..10]
echo "sub3=", substr(s, 6, 8)
echo "sub4=", substr(s, 6)

# setLen
var grow = "ab"
grow.setLen(5)
grow[2] = 'c'
grow[3] = 'd'
grow[4] = 'e'
echo "grow=", grow, " len=", grow.len
grow.setLen(3)
echo "shrink=", grow, " len=", grow.len

# String iteration
var countL = 0
for ch in s:
  if ch == 'l': inc(countL)
echo "l_count=", countL

# Conversions
echo "conv=", $12345, "|", $(-99), "|", $true, "|", $false, "|", $'Z'
