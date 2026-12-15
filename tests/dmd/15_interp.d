module t15_interp;

// Test 15: Pure-PIR LIR interpreter (--interp) test
import core.stdc.stdio : printf;

int gcd(int a, int b) {
    while (b != 0) {
        int t = a % b;
        a = b;
        b = t;
    }
    return a;
}

int main() {
    int[] arr;
    arr ~= 12;
    arr ~= 18;
    arr ~= 24;
    int g = gcd(arr[0], arr[1]);
    g = gcd(g, arr[2]);
    printf("interp=%zu:%d\n", arr.length, g);
    return 0;
}
