/*
 * ISO C99 §5.2.4.1: Minimum translation limit of 63 significant initial
 * characters in internal identifiers and 31 in external identifiers.
 */
static int internal_ident_0123456789_0123456789_0123456789_0123456789_01A = 1;
static int internal_ident_0123456789_0123456789_0123456789_0123456789_01B = 2;

int external_ident_0123456789_0123A(void) {
    return internal_ident_0123456789_0123456789_0123456789_0123456789_01A;
}

int external_ident_0123456789_0123B(void) {
    return internal_ident_0123456789_0123456789_0123456789_0123456789_01B;
}
