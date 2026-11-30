/* C99 §6.5.16.1: Assigning const int * to int * discards qualifier */
int *f(const int *p) { return p; }
