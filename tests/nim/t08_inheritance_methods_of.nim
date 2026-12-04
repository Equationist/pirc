# Test 08: Single inheritance (RootObj), `of` runtime subtype checks,
# and dynamic `method` dispatch.

type
  Shape = ref object of RootObj
    name: string

  Circle = ref object of Shape
    radius: int

  Rect = ref object of Shape
    w, h: int

  Square = ref object of Rect

method area2(s: Shape): int {.base.} =
  0

method area2(c: Circle): int =
  # approximate 3 * r * r for deterministic integer output
  3 * c.radius * c.radius

method area2(r: Rect): int =
  r.w * r.h

method tag(s: Shape): string {.base.} =
  "shape:" & s.name

method tag(sq: Square): string =
  "square:" & sq.name

let shapes: seq[Shape] = @[
  Shape(Circle(name: "c1", radius: 4)),
  Shape(Rect(name: "r1", w: 5, h: 6)),
  Shape(Square(name: "s1", w: 7, h: 7))
]

for s in shapes:
  echo s.tag(), " area=", s.area2(),
       " isShape=", (s of Shape),
       " isCircle=", (s of Circle),
       " isRect=", (s of Rect),
       " isSquare=", (s of Square)
