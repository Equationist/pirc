/*
 * ISO C99 §6.7.2, §6.7.5.2, §6.7.5.3: Complex type specifier orderings,
 * VLA star [*] prototypes, and static/qualified array parameters.
 */
void vla_star_proto(int n, int m, double a[*][*]);
void vla_qual_proto(int n, int a[static const restrict 4], double b[restrict volatile n]);

float _Complex fc1;
_Complex float fc2;
double _Complex dc1;
_Complex double dc2;
long double _Complex ldc1;
double long _Complex ldc2;
_Complex long double ldc3;
long _Complex double ldc4;
double _Complex long ldc5;

int (*(*c99_decl_fn(int x))[4])(double _Complex);

void vla_star_proto(int n, int m, double a[n][m]) {
    if (n > 0 && m > 0) {
        a[0][0] = 1.0;
    }
}

void vla_qual_proto(int n, int a[static const restrict 4], double b[restrict volatile n]) {
    if (n > 0) {
        b[0] = (double)a[0];
    }
}
