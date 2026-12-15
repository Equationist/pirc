module mathutil;

__gshared int g_init_val = 0;

static this() {
    g_init_val = 100;
}

int square(int x) {
    return x * x;
}

struct Accum {
    int total;
    void add(int v) { total += v; }
}
