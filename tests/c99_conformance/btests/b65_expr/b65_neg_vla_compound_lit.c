/* C99 §6.5.2.5p1: Compound literal cannot have VLA type */
int f(int n) { return ((int [n]){ 1 })[0]; }
