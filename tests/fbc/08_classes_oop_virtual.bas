' Test 08: Classes/UDTs with constructors, destructors, operators, properties, inheritance, VIRTUAL/OVERRIDE, NEW/DELETE

dim shared as integer ctor_cnt = 0
dim shared as integer dtor_cnt = 0

type Vec2
    as integer x, y
    declare constructor()
    declare constructor(byval x_ as integer, byval y_ as integer)
    declare destructor()
    declare property mag2() as integer
    declare operator cast() as string
end type

constructor Vec2()
    x = 0 : y = 0
    ctor_cnt += 1
end constructor

constructor Vec2(byval x_ as integer, byval y_ as integer)
    x = x_ : y = y_
    ctor_cnt += 1
end constructor

destructor Vec2()
    dtor_cnt += 1
end destructor

property Vec2.mag2() as integer
    return x * x + y * y
end property

operator Vec2.cast() as string
    return "(" + str(x) + "," + str(y) + ")"
end operator

operator +(byref a as const Vec2, byref b as const Vec2) as Vec2
    return Vec2(a.x + b.x, a.y + b.y)
end operator

scope
    dim as Vec2 a = Vec2(3, 4)
    dim as Vec2 b = Vec2(1, 2)
    dim as Vec2 c = a + b
    print "vec="; cast(string, c); " mag2="; c.mag2
end scope
print "ctors="; ctor_cnt; " dtors="; dtor_cnt

' Polymorphism with EXTENDS OBJECT, VIRTUAL, ABSTRACT, OVERRIDE, IS RTTI, NEW/DELETE
type Shape extends object
    declare abstract function area() as integer
    declare virtual function kind() as string
    declare virtual destructor()
end type

function Shape.kind() as string
    return "Shape"
end function

destructor Shape()
end destructor

type Rect extends Shape
    as integer w, h
    declare constructor()
    declare constructor(byval w_ as integer, byval h_ as integer)
    declare function area() as integer override
    declare virtual function kind() as string override
end type

constructor Rect()
    w = 0 : h = 0
end constructor

constructor Rect(byval w_ as integer, byval h_ as integer)
    w = w_ : h = h_
end constructor

function Rect.area() as integer
    return w * h
end function

function Rect.kind() as string
    return "Rect"
end function

type Square extends Rect
    declare constructor(byval s_ as integer)
    declare function kind() as string override
end type

constructor Square(byval s_ as integer)
    base(s_, s_)
end constructor

function Square.kind() as string
    return "Square"
end function

dim as Shape ptr s1 = new Rect(4, 5)
dim as Shape ptr s2 = new Square(6)
print "s1="; s1->kind(); " area="; s1->area(); " isRect="; (*s1 is Rect); " isSq="; (*s1 is Square)
print "s2="; s2->kind(); " area="; s2->area(); " isRect="; (*s2 is Rect); " isSq="; (*s2 is Square)
delete s1
delete s2
