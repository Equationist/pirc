module t11_delegates_closures;

// Test 11: Delegates, escaping heap closures, nested functions, method delegates, opApply
import core.stdc.stdio : printf;

int delegate(int) makeAdder(int base) {
    int step = base * 2;
    return (int x) => base + step + x;
}

struct Counter {
    int n;
    int add(int d) {
        n += d;
        return n;
    }
}

struct Range {
    int lo, hi;
    int opApply(scope int delegate(ref int) dg) {
        for (int i = lo; i < hi; i++) {
            int cur = i;
            int r = dg(cur);
            if (r) return r;
        }
        return 0;
    }
}

int main() {
    auto f1 = makeAdder(5);
    auto f2 = makeAdder(10);
    printf("closure=%d %d\n", f1(3), f2(3));

    int acc = 0;
    void accum(int v) { acc += v; }
    accum(4);
    accum(6);
    printf("nested=%d\n", acc);

    Counter c = Counter(10);
    int delegate(int) dg = &c.add;
    int r1 = dg(5);
    int r2 = dg(7);
    printf("method_dg=%d %d %d\n", r1, r2, c.n);

    int rsum = 0;
    foreach (x; Range(1, 6)) {
        if (x == 4) break;
        rsum += x * 10;
    }
    printf("opApply=%d\n", rsum);
    return 0;
}
