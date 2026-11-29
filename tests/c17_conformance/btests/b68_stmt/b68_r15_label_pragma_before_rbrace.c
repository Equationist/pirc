/* C17 §6.8.1: label cannot appear at end of compound statement even with _Pragma */
void f(void) {
L:
    _Pragma("pack(push, 1)")
    _Pragma("pack(pop)")
}
