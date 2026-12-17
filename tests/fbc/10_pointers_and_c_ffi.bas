' Test 10: Pointers, ALLOCATE/DEALLOCATE, PEEK/POKE, EXTERN "C" (snprintf, qsort callback), CVA_* varargs

extern "C"
    declare function snprintf(byval buf as zstring ptr, byval sz as uinteger, byval fmt as const zstring ptr, ...) as long
    declare sub qsort(byval base_ as any ptr, byval nmemb as uinteger, byval size as uinteger, byval compar as function cdecl(byval as const any ptr, byval as const any ptr) as long)
end extern

' Pointer arithmetic & heap allocation
dim as long ptr p = callocate(5, sizeof(long))
for i as integer = 0 to 4
    p[i] = (5 - i) * 10
next
print "ptr_diff="; (cptr(ubyte ptr, @p[4]) - cptr(ubyte ptr, @p[1]))

' PEEK / POKE
dim as ubyte raw(0 to 3)
poke ubyte, @raw(0), 11
poke ubyte, @raw(1), 22
print "peek="; peek(ubyte, @raw(0)); " "; peek(ubyte, @raw(1))

' qsort with FreeBASIC cdecl callback
function cmp_long cdecl (byval a as const any ptr, byval b as const any ptr) as long
    dim as long va = *cptr(const long ptr, a)
    dim as long vb = *cptr(const long ptr, b)
    if va < vb then return -1
    if va > vb then return 1
    return 0
end function

qsort(p, 5, sizeof(long), @cmp_long)
print "sorted:";
for i as integer = 0 to 4
    print p[i];
next
print ""
deallocate(p)

' Variadic C call (snprintf with int, double, string)
dim as zstring * 64 buf
snprintf(@buf, 64, "n=%d f=%.2f s=%s", clng(42), cdbl(3.25), @"ok")
print "snprintf="; buf

' FreeBASIC CVA_LIST / CVA_START / CVA_ARG / CVA_COPY / CVA_END
function sum_va cdecl (byval count as integer, ...) as integer
    dim as cva_list ap, ap2
    cva_start(ap, count)
    cva_copy(ap2, ap)
    dim as integer total = 0
    for i as integer = 1 to count
        total += cva_arg(ap, integer)
    next
    ' Verify cva_copy reads the same first element
    dim as integer first_v = cva_arg(ap2, integer)
    cva_end(ap2)
    cva_end(ap)
    return total * 100 + first_v
end function

print "cva="; sum_va(4, cint(5), cint(10), cint(15), cint(20))
