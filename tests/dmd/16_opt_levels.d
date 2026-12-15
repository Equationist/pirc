module t16_opt_levels;

// Test 16: Optimization level equivalence (-O0, -O1, -O2)
import core.stdc.stdio : printf;

int collatz(int n) {
    int steps = 0;
    while (n != 1) {
        if ((n & 1) == 0) n >>= 1;
        else n = 3 * n + 1;
        steps++;
    }
    return steps;
}

int main() {
    int total = 0;
    for (int i = 1; i <= 30; i++)
        total += collatz(i);
    printf("opt=%d %d\n", collatz(27), total);
    return 0;
}
