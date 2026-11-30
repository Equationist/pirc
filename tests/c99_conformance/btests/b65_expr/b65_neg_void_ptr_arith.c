/* C99 §6.5.6p2: Pointer arithmetic on void * is forbidden */
void *f(void *p) { return p + 1; }
