/* C99 §6.8.4.2p1: switch controlling expression must be integer */
int f(double _Complex z) { switch (z) { default: return 0; } }
