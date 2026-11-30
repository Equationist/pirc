/* C99 §6.5.4: Cannot cast _Complex to pointer */
void *f(double _Complex z) { return (void *)z; }
