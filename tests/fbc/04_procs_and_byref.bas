' Test 04: Procedures, BYVAL/BYREF, optional args, STATIC locals, OVERLOAD, BYREF return, proc ptrs, PASCAL

' Two functions both with STATIC x as integer (tests unique module-level naming in PIR)
function counter_a() as integer
    static as integer x = 10
    x += 1
    return x
end function

function counter_b() as integer
    static as integer x = 100
    x += 5
    return x
end function

print "cnt:"; counter_a(); counter_a(); counter_b(); counter_b(); counter_a()

' BYREF & optional parameters
sub add_to(byref acc as integer, byval delta as integer = 10, byval scale as integer = 1)
    acc += delta * scale
end sub

dim as integer v = 5
add_to(v)
add_to(v, 3)
add_to(v, 4, 2)
print "byref="; v

' Function overloading
function combine overload (byval a as integer, byval b as integer) as integer
    return a + b
end function

function combine overload (byval a as double, byval b as double) as integer
    return clng((a + b) * 10.0)
end function

print "ovl="; combine(3, 4); " "; combine(1.5, 2.2)

' BYREF return value
dim shared as integer g_slot = 42
function get_slot() byref as integer
    return g_slot
end function

get_slot() = 99
print "byref_ret="; g_slot; " "; get_slot()

' Function pointers (call_indirect + .sig)
function op_add(byval a as integer, byval b as integer) as integer
    return a + b
end function

function op_mul(byval a as integer, byval b as integer) as integer
    return a * b
end function

function apply(byval fn as function(byval as integer, byval as integer) as integer, byval x as integer, byval y as integer) as integer
    return fn(x, y)
end function

print "fp="; apply(@op_add, 6, 7); " "; apply(@op_mul, 6, 7)

' PASCAL calling convention (argument order reversal test)
function pascal_sub pascal (byval a as integer, byval b as integer, byval c as integer) as integer
    return a * 100 + b * 10 + c
end function

print "pascal="; pascal_sub(1, 2, 3)

' Mutual recursion
declare function is_odd(byval n as integer) as integer
function is_even(byval n as integer) as integer
    if n = 0 then return 1
    return is_odd(n - 1)
end function
function is_odd(byval n as integer) as integer
    if n = 0 then return 0
    return is_even(n - 1)
end function
print "rec="; is_even(10); " "; is_odd(10); " "; is_even(7); " "; is_odd(7)
