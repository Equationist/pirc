/* C11 §6.5.1.1: _Generic is not valid in C99 */
int f(void) { return _Generic(1, int: 1); }
