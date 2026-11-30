/* C99 §6.5.2.4p1: Postfix ++ forbidden on _Complex */
void f(double _Complex z) { z++; }
