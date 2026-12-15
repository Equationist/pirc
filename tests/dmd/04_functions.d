module t04_functions;

// Test 04: Functions (recursion, ref/out, default args, overloading, UFCS, function pointers)
import core.stdc.stdio : printf;

int fib(int n) {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
}

void swapInts(ref int a, ref int b) {
    int t = a;
    a = b;
    b = t;
}

void divmod(int a, int b, out int q, out int r) {
    q = a / b;
    r = a % b;
}

int addDefault(int x, int y = 10, int z = 100) {
    return x + y + z;
}

int overloaded(int x) { return x * 2; }
int overloaded(int x, int y) { return x + y; }
int overloaded(const(char)* s) { return s[0]; }

int doubled(int x) { return x * 2; }
int plusOne(int x) { return x + 1; }

int applyFn(int function(int) fn, int v) {
    return fn(v);
}

int main() {
    int x = 11, y = 22;
    swapInts(x, y);
    int q = 999, r = 999;
    divmod(47, 5, q, r);

    printf("fib=%d swap=%d,%d divmod=%d,%d\n", fib(10), x, y, q, r);
    printf("def=%d %d %d\n", addDefault(1), addDefault(1, 2), addDefault(1, 2, 3));
    printf("ovl=%d %d %d\n", overloaded(7), overloaded(3, 4), overloaded("A"));
    printf("ufcs=%d fp=%d\n", 5.doubled.plusOne, applyFn(&doubled, 21));
    return 0;
}
