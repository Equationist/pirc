module t13_ffi_varargs;

// Test 13: C FFI (snprintf, qsort) and C variadic functions (va_list/va_start/va_arg/va_end)
import core.stdc.stdio : printf, snprintf;
import core.stdc.stdlib : qsort;
import core.stdc.stdarg;

extern(C) int cmpInt(const(void)* a, const(void)* b) {
    int va = *cast(const(int)*)a;
    int vb = *cast(const(int)*)b;
    return (va > vb) - (va < vb);
}

extern(C) int sumVarargs(int count, ...) {
    va_list ap;
    va_start(ap, count);
    int total = 0;
    for (int i = 0; i < count; i++) {
        total += va_arg!int(ap);
    }
    va_end(ap);
    return total;
}

int main() {
    char[64] buf;
    int n = snprintf(buf.ptr, buf.length, "val=%d:%s", 123, "ok".ptr);
    printf("fmt=%d:%s\n", n, buf.ptr);

    int[5] nums = [42, 7, 19, 3, 25];
    qsort(nums.ptr, nums.length, int.sizeof, &cmpInt);
    printf("sorted=%d,%d,%d,%d,%d\n", nums[0], nums[1], nums[2], nums[3], nums[4]);

    int s = sumVarargs(4, 10, 20, 30, 40);
    printf("varargs=%d\n", s);
    return 0;
}
