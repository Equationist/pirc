' Test 07: UDTs, nested structs, unions, anonymous unions, FIELD=1 packed, bitfields, byval/retbuf ABI, WITH

type Point2D
    as double x
    as double y
end type

type MixedSmall
    as long a
    as double b
end type

type BigStruct
    as longint v(0 to 5)
end type

' Pass and return HFA struct { f64, f64 } by value (tests AAPCS64 HFA / SysV xmm ABI via byval/retbuf)
function add_pts(byval p as Point2D, byval q as Point2D) as Point2D
    dim as Point2D r
    r.x = p.x + q.x
    r.y = p.y + q.y
    return r
end function

' Pass and return mixed { i32, f64 } by value
function make_mixed(byval a as long, byval b as double) as MixedSmall
    dim as MixedSmall m
    m.a = a * 2
    m.b = b + 1.5
    return m
end function

' Pass and return large 48-byte struct by value
function sum_big(byval b as BigStruct) as BigStruct
    dim as BigStruct res
    for i as integer = 0 to 5
        res.v(i) = b.v(i) + i
    next
    return res
end function

dim as Point2D p1 = (1.5, 2.5), p2 = (3.0, -0.5)
dim as Point2D p3 = add_pts(p1, p2)
print "pt="; clng(p3.x * 10); " "; clng(p3.y * 10)

dim as MixedSmall ms = make_mixed(7, 2.5)
print "mixed="; ms.a; " "; clng(ms.b * 10)

dim as BigStruct bs = ({10, 20, 30, 40, 50, 60})
dim as BigStruct bs2 = sum_big(bs)
print "big="; bs2.v(0); " "; bs2.v(3); " "; bs2.v(5)

' Anonymous union inside TYPE
type Tagged
    as long tag
    union
        as long iv
        as single fv
        type
            as ubyte b0, b1, b2, b3
        end type
    end union
end type

dim as Tagged t
t.tag = 1
t.iv = &h11223344l
print "union="; t.b0; " "; t.b1; " "; t.b2; " "; t.b3

' Packed struct (FIELD = 1) -> unaligned 32-bit/64-bit accesses
type PackedRec field = 1
    as ubyte tag
    as long x
    as longint y
end type

dim as PackedRec pr
with pr
    .tag = 7
    .x = 123456
    .y = 9876543210ll
end with
print "packed_sz="; sizeof(PackedRec); " v="; pr.tag; " "; pr.x; " "; pr.y

' Bitfields
type Flags
    as ulong a : 3
    as ulong b : 5
    as ulong c : 12
    as long  s : 4
end type

dim as Flags fl
fl.a = 5
fl.b = 19
fl.c = 1234
fl.s = -3
print "bf="; fl.a; " "; fl.b; " "; fl.c; " "; fl.s
