/* C99 §6.7.8p3: VLA cannot have initializer */
int f(int n) { int a[n] = { 1 }; return a[0]; }
