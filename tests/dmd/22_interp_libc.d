// Test 22: --interp mode with user calls to malloc/calloc/memcmp (no duplicate .proc extern).
module interp_libc;

import core.stdc.stdio : printf;
import core.stdc.stdlib : malloc, calloc, free;
import core.stdc.string : memcmp;

int main()
{
    int* a = cast(int*)malloc(4 * int.sizeof);
    int* b = cast(int*)calloc(4, int.sizeof);
    a[0] = 0; a[1] = 0; a[2] = 0; a[3] = 0;
    int eq = (memcmp(a, b, 4 * int.sizeof) == 0) ? 1 : 0;
    int[] s = [10, 20, 30];
    int[] t = [10, 20, 30];
    int aeq = (s == t) ? 1 : 0;
    free(a);
    free(b);
    printf("interp_libc=%d:%d\n", eq, aeq);
    return 0;
}
