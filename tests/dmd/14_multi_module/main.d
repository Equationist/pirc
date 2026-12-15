// Test 14: Multi-module imports and module static this()
import core.stdc.stdio : printf;
import mathutil;

int main() {
    Accum a;
    a.add(square(3));
    a.add(square(4));
    printf("mod=%d acc=%d\n", g_init_val, a.total);
    return 0;
}
