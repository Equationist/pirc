module t05_structs_unions;

// Test 05: Structs, unions, constructors, destructors, operator overloading, alias this
import core.stdc.stdio : printf;

struct Vec2 {
    int x = 1;
    int y = 2;

    this(int a, int b) {
        x = a;
        y = b;
    }

    Vec2 opBinary(string op)(Vec2 rhs) const {
        static if (op == "+")
            return Vec2(x + rhs.x, y + rhs.y);
        else static if (op == "-")
            return Vec2(x - rhs.x, y - rhs.y);
        else static if (op == "*")
            return Vec2(x * rhs.x, y * rhs.y);
    }

    int opCmp(const ref Vec2 rhs) const {
        int da = x * x + y * y;
        int db = rhs.x * rhs.x + rhs.y * rhs.y;
        return da < db ? -1 : (da > db ? 1 : 0);
    }

    bool opEquals(const Vec2 rhs) const {
        return x == rhs.x && y == rhs.y;
    }

    int dot(Vec2 other) const {
        return x * other.x + y * other.y;
    }
}

struct Wrapper {
    int val;
    alias val this;
}

union Bits {
    uint u;
    ubyte[4] b;
}

int g_dtors = 0;
struct Scoped {
    int id;
    ~this() {
        g_dtors += id;
    }
}

int main() {
    Vec2 def;
    Vec2 a = Vec2(3, 4);
    Vec2 b = Vec2(1, 5);
    Vec2 c = a + b;
    Vec2 d = a - b;
    Vec2 e = a * b;
    printf("def=%d,%d sum=%d,%d diff=%d,%d prod=%d,%d dot=%d\n",
           def.x, def.y, c.x, c.y, d.x, d.y, e.x, e.y, a.dot(b));
    printf("cmp=%d eq=%d\n", a < b ? 1 : 0, a == Vec2(3, 4) ? 1 : 0);

    Wrapper w = Wrapper(40);
    int wsum = w + 2;
    printf("alias_this=%d\n", wsum);

    Bits u;
    u.u = 0x04030201u;
    printf("union=%u,%u,%u,%u\n", u.b[0], u.b[1], u.b[2], u.b[3]);

    {
        Scoped s1 = Scoped(10);
        Scoped s2 = Scoped(20);
    }
    printf("dtors=%d\n", g_dtors);
    return 0;
}
