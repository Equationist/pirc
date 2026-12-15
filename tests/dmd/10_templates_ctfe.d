module t10_templates_ctfe;

// Test 10: Templates, IFTI, static if, static foreach, recursive CTFE, string mixins, __traits
import core.stdc.stdio : printf;

T maxOf(T)(T a, T b) {
    return a > b ? a : b;
}

struct Pair(A, B) {
    A first;
    B second;
}

ulong ctfeFact(ulong n) {
    if (n <= 1) return 1;
    return n * ctfeFact(n - 1);
}

enum ulong FACT10 = ctfeFact(10);

string makeAdderMixin(string name, int delta) {
    return "int " ~ name ~ "(int x) { return x + " ~ (delta == 5 ? "5" : "10") ~ "; }";
}

mixin(makeAdderMixin("addFive", 5));
mixin(makeAdderMixin("addTen", 10));

struct Sample {
    int a;
    double b;
    int c;
}

int main() {
    auto m1 = maxOf(10, 25);
    auto m2 = maxOf(3.5, 1.25);
    auto p = Pair!(int, long)(7, 99);

    int sfSum = 0;
    static foreach (i; 1 .. 6) {
        static if (i % 2 == 1)
            sfSum += i * i;
    }

    enum nFields = __traits(allMembers, Sample).length;
    static assert(__traits(hasMember, Sample, "b"));
    static assert(!__traits(hasMember, Sample, "missing"));

    printf("tmpl=%d %.2f pair=%d,%lld\n", m1, m2, p.first, cast(long)p.second);
    printf("ctfe=%llu mixin=%d,%d sf=%d traits=%zu\n",
           cast(ulong)FACT10, addFive(3), addTen(3), sfSum, nFields);
    return 0;
}
