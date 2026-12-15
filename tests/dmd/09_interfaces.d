module t09_interfaces;

// Test 09: Interfaces, multiple interface implementation, interface dispatch, cast(Class)iface
import core.stdc.stdio : printf;

interface Adder {
    int add(int x);
}

interface Multiplier {
    int mul(int x);
}

class Calc : Adder, Multiplier {
    int base;
    this(int b) { base = b; }
    int add(int x) { return base + x; }
    int mul(int x) { return base * x; }
}

int useAdder(Adder a, int v) { return a.add(v); }
int useMul(Multiplier m, int v) { return m.mul(v); }

int main() {
    Calc c = new Calc(7);
    Adder a = c;
    Multiplier m = c;

    Calc backA = cast(Calc)a;
    Calc backM = cast(Calc)m;
    Adder cross = cast(Adder)m;

    printf("iface=%d %d\n", useAdder(a, 5), useMul(m, 6));
    printf("back=%d %d cross=%d\n",
           backA ? backA.base : -1,
           backM ? backM.base : -1,
           cross ? cross.add(3) : -1);
    return 0;
}
