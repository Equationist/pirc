/* C99 §6.7.2.1p16: Flexible array member must be last */
struct S { int n; int a[]; int after; };
