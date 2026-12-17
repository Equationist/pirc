' Test 03: Control flow, loops, SELECT CASE AS CONST (jump table -> PIR switch), IIF, short-circuit

' FOR loops (positive, negative step, EXIT FOR, CONTINUE FOR)
dim as integer sum1 = 0
for i as integer = 1 to 20 step 2
    if i = 9 then continue for
    if i > 15 then exit for
    sum1 += i
next
print "sum1="; sum1

dim as integer sum2 = 0
for j as integer = 10 to 0 step -3
    sum2 += j
next
print "sum2="; sum2

' DO / LOOP / WHILE / WEND
dim as integer k = 1, prod = 1
do while k <= 6
    prod *= k
    k += 1
loop
print "prod="; prod

' SELECT CASE AS CONST (non-zero bias + sparse cases -> PIR switch)
function classify(byval x as integer) as integer
    select case as const x
    case 100
        return 1
    case 102, 103
        return 2
    case 105 to 108
        return 3
    case 115
        return 4
    case else
        return -1
    end select
end function

for x as integer = 99 to 116
    print classify(x);
next
print ""

' Negative bias SELECT CASE AS CONST
function classify_neg(byval x as integer) as integer
    select case as const x
    case -5 : return 10
    case -2 : return 20
    case 0  : return 30
    case 3  : return 40
    case else : return 0
    end select
end function
print "neg_sw:"; classify_neg(-6); classify_neg(-5); classify_neg(-2); classify_neg(0); classify_neg(3); classify_neg(4)

' IIF and short-circuit ANDALSO / ORELSE
dim shared as integer side_cnt = 0
function bump(byval v as integer) as integer
    side_cnt += 1
    return v
end function

dim as integer r1 = iif(1 = 1, bump(10), bump(20))
dim as integer r2 = iif(1 = 2, bump(30), bump(40))
print "iif="; r1; " "; r2; " side="; side_cnt

dim as integer sc = 0
if (0 <> 0) andalso (bump(1) <> 0) then sc += 1
if (1 = 1) orelse (bump(1) <> 0) then sc += 2
if (1 = 1) andalso (bump(1) <> 0) then sc += 4
print "sc="; sc; " side2="; side_cnt

' GOTO
dim as integer g = 0
goto skip_add
g += 100
skip_add:
g += 7
print "goto="; g
