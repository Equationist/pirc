module t03_control_flow;

// Test 03: Control flow (if/else, loops, foreach, switch/final switch/string switch, labeled break/continue, goto)
import core.stdc.stdio : printf;

enum Color { red, green, blue }

int colorCode(Color c) {
    final switch (c) {
        case Color.red:   return 10;
        case Color.green: return 20;
        case Color.blue:  return 30;
    }
}

int strSwitch(string s) {
    switch (s) {
        case "alpha": return 1;
        case "beta":  return 2;
        case "gamma": return 3;
        default:      return -1;
    }
}

int main() {
    int sum = 0;
    int i = 0;
    while (i < 5) {
        sum += i;
        i++;
    }
    int dsum = 0;
    do {
        dsum += i;
        i--;
    } while (i > 0);

    int fsum = 0;
    for (int k = 1; k <= 10; k++) {
        if (k % 2 == 0) continue;
        fsum += k;
    }

    int rsum = 0;
    foreach (v; 1 .. 6)
        rsum += v;

    int rev = 0;
    foreach_reverse (v; 1 .. 5)
        rev = rev * 10 + v;

    int[4] arr = [1, 2, 3, 4];
    foreach (ref el; arr)
        el *= 3;

    // Labeled break / continue
    int pairs = 0;
    Outer: for (int x = 0; x < 4; x++) {
        for (int y = 0; y < 4; y++) {
            if (y == 2) continue Outer;
            if (x == 3) break Outer;
            pairs += 1;
        }
    }

    // Goto + int switch + goto case
    int sw = 0;
    switch (2) {
        case 1: sw += 100; break;
        case 2: sw += 10; goto case 3;
        case 3: sw += 5; break;
        default: sw += 999; break;
    }

    int g = 0;
    goto Lskip;
    g = 99;
Lskip:
    g += 7;

    printf("loops=%d %d %d %d %d\n", sum, dsum, fsum, rsum, rev);
    printf("refarr=%d %d %d %d\n", arr[0], arr[1], arr[2], arr[3]);
    printf("ctrl=%d %d %d\n", pairs, sw, g);
    printf("switches=%d %d %d %d\n",
           colorCode(Color.green), strSwitch("beta"), strSwitch("gamma"), strSwitch("none"));
    return 0;
}
