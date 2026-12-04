# Test 09: Enums, $enum, small set[Enum], and large set[char] operations.

type
  Color = enum
    cRed, cGreen, cBlue, cYellow, cPurple

echo "enum=", $cRed, ",", $cBlue, ",", $cPurple, " ord=", ord(cYellow)

# Small set (fits in scalar register)
var s1: set[Color] = {cRed, cBlue}
incl(s1, cYellow)
excl(s1, cRed)
echo "small_in=", (cRed in s1), ",", (cBlue in s1), ",", (cYellow in s1)
echo "small_card=", card(s1)

let s2: set[Color] = {cBlue, cPurple}
let su = s1 + s2
let si = s1 * s2
let sd = s1 - s2
echo "small_ops=", card(su), ",", card(si), ",", card(sd), ",", (si <= s1), ",", (s1 == s1)

# Large set (256-bit char set -> 32-byte bitset)
var vowels: set[char] = {'a', 'e', 'i', 'o', 'u'}
incl(vowels, 'y')
let digits: set[char] = {'0'..'9'}
let both = vowels + digits
echo "char_in=", ('e' in vowels), ",", ('z' in vowels), ",", ('7' in digits), ",", ('y' in both)
echo "char_card=", card(vowels), ",", card(digits), ",", card(both)
echo "char_sub=", (vowels <= both), ",", (digits <= vowels), ",", (vowels == {'a', 'e', 'i', 'o', 'u', 'y'})

var vCount = 0
let sample = "hello nim 2026"
for ch in sample:
  if ch in vowels: inc(vCount)
echo "vowel_count=", vCount
