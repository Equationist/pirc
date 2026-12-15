module t06_arrays_slices;

// Test 06: Static arrays, dynamic arrays, slices ($), ~, ~=, .dup, .length=, equality/comparison, strings
import core.stdc.stdio : printf;

int main() {
    int[5] sa = [10, 20, 30, 40, 50];
    int[] sl = sa[1 .. $ - 1];
    printf("slice=%zu:%d,%d,%d\n", sl.length, sl[0], sl[1], sl[$ - 1]);

    int[] dyn;
    dyn ~= 3;
    dyn ~= 6;
    dyn ~= 9;
    int[] dyn2 = dyn ~ [12, 15];
    int[] copy = dyn2.dup;
    copy[0] = 99;
    printf("dyn=%zu:%d,%d dyn2=%zu:%d,%d copy0=%d\n",
           dyn.length, dyn[0], dyn[$ - 1], dyn2.length, dyn2[0], dyn2[$ - 1], copy[0]);

    dyn.length = 5;
    printf("grown=%zu:%d,%d\n", dyn.length, dyn[2], dyn[4]);

    string s1 = "hello";
    string s2 = "world";
    string s3 = s1 ~ " " ~ s2;
    printf("str=%.*s len=%zu eq=%d ne=%d lt=%d\n",
           cast(int)s3.length, s3.ptr, s3.length,
           s3 == "hello world" ? 1 : 0,
           s1 != s2 ? 1 : 0,
           s1 < s2 ? 1 : 0);
    return 0;
}
