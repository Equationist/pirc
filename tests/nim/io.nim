# User module intentionally named `io.nim` to verify `isSystemLikeModule`
# checks the Nim stdlib path and never drops user modules with stdlib-like names.

var userIoInitFlag* = 77

proc userIoAdd*(x: int): int =
  userIoInitFlag += x
  result = userIoInitFlag
