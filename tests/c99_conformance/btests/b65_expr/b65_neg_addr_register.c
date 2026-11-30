/* C99 §6.5.3.2p1: Cannot take address of register object */
int *f(void) { register int r = 1; return &r; }
