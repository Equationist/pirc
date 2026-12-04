# Test 12: Exceptions - try/except/finally/raise, custom exception hierarchy,
# getCurrentExceptionMsg, catch-all, and nested try blocks.

type
  MyBaseError = object of CatchableError
  MySubError = object of MyBaseError

proc risky(mode: int): int =
  if mode == 1:
    raise newException(ValueError, "bad value")
  elif mode == 2:
    raise newException(MySubError, "sub failure")
  elif mode == 3:
    raise newException(MyBaseError, "base failure")
  return mode * 10

# Basic try / except / finally
for m in 0..3:
  var res = -1
  try:
    res = risky(m)
  except ValueError:
    echo "caught ValueError: ", getCurrentExceptionMsg()
    res = 101
  except MySubError:
    echo "caught MySubError: ", getCurrentExceptionMsg()
    res = 102
  except MyBaseError:
    echo "caught MyBaseError: ", getCurrentExceptionMsg()
    res = 103
  finally:
    echo "finally m=", m, " res=", res

# Catching subtype via base type
try:
  discard risky(2)
except MyBaseError:
  echo "base_caught_sub: ", getCurrentExceptionMsg()

# Nested try + re-raise
try:
  try:
    raise newException(ValueError, "inner boom")
  except ValueError:
    echo "inner_saw: ", getCurrentExceptionMsg()
    raise
except ValueError:
  echo "outer_saw: ", getCurrentExceptionMsg()
