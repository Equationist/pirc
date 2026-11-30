/* C99 §6.5.4: Cannot cast pointer to _Complex */
double _Complex f(void *p) { return (double _Complex)p; }
