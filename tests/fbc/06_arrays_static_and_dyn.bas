' Test 06: Static arrays, negative lower bounds, 2D arrays, dynamic REDIM/PRESERVE, BYDESC, SWAP

' Static 1D array with negative lower bound
dim as integer a(-3 to 3)
for i as integer = lbound(a) to ubound(a)
    a(i) = i * i
next
print "a(-3..3):";
for i as integer = -3 to 3
    print a(i);
next
print ""

' Static 2D array
dim as integer mat(1 to 3, 1 to 3)
for r as integer = 1 to 3
    for c as integer = 1 to 3
        mat(r, c) = r * 10 + c
    next
next
print "mat(2,3)="; mat(2, 3); " mat(3,1)="; mat(3, 1)

' Passing array by descriptor
function sum_arr(arr() as integer) as integer
    dim as integer total = 0
    for i as integer = lbound(arr) to ubound(arr)
        total += arr(i)
    next
    return total
end function
print "sum_a="; sum_arr(a())

' Dynamic array REDIM + REDIM PRESERVE + ERASE
dim as integer d()
redim d(1 to 4)
for i as integer = 1 to 4
    d(i) = i * 10
next
redim preserve d(1 to 7)
d(5) = 50 : d(6) = 60 : d(7) = 70
print "dyn:"; lbound(d); ubound(d); sum_arr(d())

' SWAP on scalars and array elements
swap d(1), d(7)
print "swapped="; d(1); " "; d(7)
erase d

' Dynamic array of strings
dim as string words()
redim words(0 to 2)
words(0) = "one" : words(1) = "two" : words(2) = "three"
swap words(0), words(2)
print "words="; words(0); ","; words(1); ","; words(2)
