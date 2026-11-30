/* C11 §6.7.2.1p13: Anonymous union member is not valid in C99 */
struct S { union { int a; float b; }; };
