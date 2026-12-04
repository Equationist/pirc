# Helper module imported by 15_multi_module.nim

type
  Vec2* = object
    x*, y*: int

var helperInitCount*: int = 0
helperInitCount = 7

proc vecAdd*(a, b: Vec2): Vec2 =
  Vec2(x: a.x + b.x, y: a.y + b.y)

proc vecDot*(a, b: Vec2): int =
  a.x * b.x + a.y * b.y

proc factorial*(n: int): int =
  result = 1
  for i in 2..n:
    result *= i
