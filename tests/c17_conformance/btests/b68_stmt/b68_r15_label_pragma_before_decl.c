/* C17 §6.8.1: label cannot precede a declaration even with intervening _Pragma */
int f(void) {
L:
    _Pragma("pack(push, 1)")
    _Pragma("pack(pop)")
    int x = 1;
    return x;
}
