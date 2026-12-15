module t02_floats;

// Test 02: Floating-point arithmetic, comparisons, casts, math functions
import core.stdc.stdio : printf;
import core.stdc.math : sqrt, floor, ceil, fabs, fmod;

int main() {
    double x = 3.5, y = 2.0;
    printf("f64=%.2f %.2f %.2f %.2f\n", x + y, x - y, x * y, x / y);

    float fx = 1.5f, fy = 4.0f;
    printf("f32=%.2f %.2f\n", cast(double)(fx * fy), cast(double)(fy / fx));

    int cmp1 = (x > y) ? 1 : 0;
    int cmp2 = (x < y) ? 1 : 0;
    int cmp3 = (x == 3.5) ? 1 : 0;
    int cmp4 = (x != y) ? 1 : 0;
    printf("cmp=%d %d %d %d\n", cmp1, cmp2, cmp3, cmp4);

    int iv = cast(int)(-7.9);
    uint uv = cast(uint)42.7;
    double fromI = cast(double)(-123);
    printf("cast=%d %u %.1f\n", iv, uv, fromI);

    printf("math=%.2f %.1f %.1f %.2f %.2f\n",
           sqrt(9.0), floor(3.7), ceil(3.2), fabs(-5.25), fmod(10.5, 4.0));
    return 0;
}
