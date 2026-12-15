module t17_cross_target;

// Test 17: Cross-target assembly lowering (-S --target=x86_64-apple-darwin & riscv64-unknown-linux-gnu)
import core.stdc.stdio : printf;

int dot4(const(int)* a, const(int)* b) {
    int s = 0;
    for (int i = 0; i < 4; i++)
        s += a[i] * b[i];
    return s;
}

int main() {
    int[4] x = [1, 2, 3, 4];
    int[4] y = [5, 6, 7, 8];
    printf("cross=%d\n", dot4(x.ptr, y.ptr));
    return 0;
}
