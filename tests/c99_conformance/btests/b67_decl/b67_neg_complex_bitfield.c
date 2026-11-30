/* C99 §6.7.2.1p4: Bit-field cannot have _Complex type */
struct S { double _Complex z : 4; };
