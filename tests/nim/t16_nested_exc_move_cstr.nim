# Test 16: Regression tests for nested try/except current exception stack,
# scalar move(x) zeroing, and cstring equality (nil != "").

# 1. Nested try/except preserving outer current exception (normal exit, early return, reraise)
proc innerReturn(): int =
  try:
    raise newException(IOError, "inner_ret_err")
  except IOError:
    echo "in_ret: ", getCurrentExceptionMsg()
    return 77

try:
  try:
    raise newException(ValueError, "outer_msg")
  except ValueError:
    echo "outer_before: ", getCurrentExceptionMsg()
    try:
      raise newException(IOError, "inner_msg")
    except IOError:
      echo "inner: ", getCurrentExceptionMsg()
    echo "outer_after: ", getCurrentExceptionMsg()
    echo "ret_val: ", innerReturn()
    echo "outer_after_ret: ", getCurrentExceptionMsg()
    raise
except ValueError:
  echo "reraised: ", getCurrentExceptionMsg()

echo "after_all_nil: ", getCurrentException() == nil

# Inner escape to grand-outer try must catch e3 and leave exception handling functional
try:
  try:
    raise newException(ValueError, "e1")
  except ValueError:
    try:
      raise newException(IOError, "e2")
    except IOError:
      raise newException(KeyError, "e3")
except KeyError:
  echo "escaped: ", getCurrentExceptionMsg()

try:
  raise newException(ValueError, "after_escape")
except ValueError:
  echo "post_escape: ", getCurrentExceptionMsg()

# 2. move(x) on scalar variables zeroes the source slot
var a: int = 42
let b = move(a)
echo "move_int: ", b, " ", a

var f: float = 3.5
let g = move(f)
echo "move_float: ", int(g * 10.0), " ", int(f * 10.0)

var flag: bool = true
let flag2 = move(flag)
echo "move_bool: ", flag2, " ", flag

var cp: cstring = "moved_cstr"
let cp2 = move(cp)
echo "move_cstr: ", cp2 == cstring("moved_cstr"), " ", cp == nil

# 3. cstring equality: nil == nil is true, nil == "" is false, equal strings true
var n1: cstring = nil
var n2: cstring = nil
var empty: cstring = ""
var s1 = "hello"
var s2 = "hel" & "lo"
var c1: cstring = cstring(s1)
var c2: cstring = cstring(s2)
var c3: cstring = "world"
echo "cstr_nil_nil: ", n1 == n2
echo "cstr_nil_empty: ", n1 == empty
echo "cstr_empty_nil: ", empty == n1
echo "cstr_empty_empty: ", empty == cstring("")
echo "cstr_eq_diffptr: ", c1 == c2
echo "cstr_ne: ", c1 == c3
