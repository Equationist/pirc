' Test 12b: Multi-module test (main module calling 12_multi_lib.bas)

namespace MathLib
    extern g_bias as integer
    declare function add_biased(byval a as integer, byval b as integer) as integer
end namespace

using MathLib

enum ColorKind
    RED = 1
    GREEN = 2
    BLUE = 4
end enum

print "multi1="; add_biased(7, 8)
g_bias = 200
print "multi2="; add_biased(7, 8); " color="; (RED or BLUE)
