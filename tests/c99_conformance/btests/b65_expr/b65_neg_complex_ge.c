/* C99 §6.5.8p2: Relational >= forbidden on _Complex */
int f(double _Complex a, double _Complex b) { return a >= b; }
