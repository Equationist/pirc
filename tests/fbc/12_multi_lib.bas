' Test 12a: Multi-module test (helper module with NAMESPACE, PUBLIC, EXTERN)

namespace MathLib
    public dim shared as integer g_bias = 100

    public function add_biased(byval a as integer, byval b as integer) as integer
        return a + b + g_bias
    end function
end namespace
