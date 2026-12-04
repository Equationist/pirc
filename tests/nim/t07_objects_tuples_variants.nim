# Test 07: Objects, tuples, tuple unpacking, case object variants, and ref objects.

type
  Point = object
    x, y: int

  NodeKind = enum
    nkInt, nkPair, nkStr

  Node = object
    case kind: NodeKind
    of nkInt:
      intVal: int
    of nkPair:
      left, right: int
    of nkStr:
      strVal: string

  ListNode = ref object
    val: int
    next: ListNode

proc addPoints(a, b: Point): Point =
  Point(x: a.x + b.x, y: a.y + b.y)

proc divModPair(a, b: int): (int, int) =
  (a div b, a mod b)

proc evalNode(n: Node): int =
  case n.kind
  of nkInt: n.intVal
  of nkPair: n.left * 100 + n.right
  of nkStr: n.strVal.len

let p1 = Point(x: 3, y: 7)
let p2 = Point(x: 10, y: -2)
let p3 = addPoints(p1, p2)
echo "pt=", p3.x, ",", p3.y

# Named and unnamed tuples + unpacking
let (q, r) = divModPair(47, 9)
echo "divmod=", q, ",", r
let named = (name: "nim", version: 22)
echo "named=", named.name, ":", named.version

# Object variants
let n1 = Node(kind: nkInt, intVal: 42)
let n2 = Node(kind: nkPair, left: 3, right: 14)
let n3 = Node(kind: nkStr, strVal: "hello!")
echo "nodes=", evalNode(n1), ",", evalNode(n2), ",", evalNode(n3)

# Ref object linked list
var head: ListNode = nil
for i in 1..5:
  var cell = ListNode(val: i * 10, next: head)
  head = cell

var sum = 0
var cur = head
while cur != nil:
  sum += cur.val
  cur = cur.next
echo "list_sum=", sum, " isNil=", (cur == nil)
