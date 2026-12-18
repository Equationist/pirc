// Test 23: Runtime array bounds checks (index & slice) and assert(cond, "msg").
module bounds_and_assert;

import core.stdc.stdio : printf;
import core.stdc.string : strcmp;

int triggerOobIndex(int[] a, int i)
{
    return a[i];
}

int[] triggerOobSlice(int[] a, size_t lo, size_t hi)
{
    return a[lo .. hi];
}

int main(string[] args)
{
    int[3] backing = [10, 20, 30];
    int[] a = backing[];
    if (args.length < 2)
    {
        assert(a[2] == 30, "should not fire");
        auto sub = a[1 .. 3];
        printf("ok=%d,%d\n", sub[0], sub[1]);
        return 0;
    }
    if (args[1] == "bounds_idx")
    {
        return triggerOobIndex(a, 5);
    }
    if (args[1] == "bounds_slice")
    {
        auto s = triggerOobSlice(a, 1, 5);
        return s[0];
    }
    if (args[1] == "assert_msg")
    {
        assert(a[0] == 999, "custom boom message");
    }
    return 0;
}
