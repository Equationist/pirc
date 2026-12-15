module t07_assoc_arrays;

// Test 07: Associative arrays (int[int], int[string], custom struct key with toHash/opEquals)
import core.stdc.stdio : printf;

struct Key {
    int a;
    int b;
    size_t toHash() const @safe pure nothrow {
        return cast(size_t)(a * 31 + b);
    }
    bool opEquals(const ref Key rhs) const @safe pure nothrow {
        return a == rhs.a && b == rhs.b;
    }
}

int main() {
    int[int] m1;
    m1[10] = 100;
    m1[20] = 200;
    m1[30] = 300;
    m1[20] = 250;
    auto p20 = 20 in m1;
    auto p99 = 99 in m1;
    bool rem = m1.remove(10);
    int sum1 = 0;
    foreach (k, v; m1)
        sum1 += k + v;
    printf("intAA=len:%zu p20:%d p99:%d rem:%d sum:%d\n",
           m1.length, p20 ? *p20 : -1, p99 ? 1 : 0, rem ? 1 : 0, sum1);

    int[string] m2;
    m2["one"] = 1;
    m2["two"] = 2;
    m2["three"] = 3;
    auto pt = "two" in m2;
    int sum2 = 0;
    foreach (k, v; m2)
        sum2 += cast(int)k.length * v;
    printf("strAA=len:%zu two:%d sum:%d\n", m2.length, pt ? *pt : -1, sum2);

    int[Key] m3;
    m3[Key(1, 2)] = 12;
    m3[Key(3, 4)] = 34;
    auto pk = Key(1, 2) in m3;
    auto pm = Key(9, 9) in m3;
    printf("structAA=len:%zu found:%d miss:%d\n",
           m3.length, pk ? *pk : -1, pm ? 1 : 0);
    return 0;
}
