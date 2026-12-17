' Test 13: Interpreter test (runs under pirc --interp -O0 and -O2 with fbc_pir_rt_interp.pir)

type Pair
    as integer a
    as integer b
end type

function make_pair(byval x as integer, byval y as integer) as Pair
    dim as Pair p
    p.a = x
    p.b = y
    return p
end function

function fib(byval n as integer) as integer
    if n <= 1 then return n
    return fib(n - 1) + fib(n - 2)
end function

dim as integer arr(0 to 4) = { 3, 1, 4, 1, 5 }
dim as integer total = 0
for i as integer = 0 to 4
    total += arr(i)
next

dim as Pair pr = make_pair(total, fib(10))
print "interp_ok"; pr.a; pr.b

dim as integer sw_sum = 0
for k as integer = 0 to 5
    select case as const k
    case 0, 2, 4 : sw_sum += k * 10
    case 1, 3    : sw_sum += k
    case else    : sw_sum += 100
    end select
next
print "sw="; sw_sum
