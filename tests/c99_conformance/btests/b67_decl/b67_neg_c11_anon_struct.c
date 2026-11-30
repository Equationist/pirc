/* C11 §6.7.2.1p13: Anonymous struct member is not valid in C99 */
struct S { struct { int a; }; int b; };
