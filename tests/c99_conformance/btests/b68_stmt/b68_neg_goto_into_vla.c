/* C99 §6.8.6.1p1: goto cannot jump into scope of VLA */
int f(int n) { goto inside; int a[n]; inside: return (int)sizeof(a); }
