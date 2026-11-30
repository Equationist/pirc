#ifndef COMPLEX_ABI_EXHAUST_H
#define COMPLEX_ABI_EXHAUST_H

#include <complex.h>

/* ARM64: s0 + (s1,s2) + (s3,s4) + (s5,s6) = 7 regs -> z4 needs 2 regs -> spills all-or-nothing! */
float _Complex clang_a64_hfa_exhaust(float lead,
                                     float _Complex z1, float _Complex z2,
                                     float _Complex z3, float _Complex z4,
                                     float tail);

/* SysV x64: 8 packed xmm0..xmm7 -> z9 spills to stack; ARM64: z1..z4 in regs, z5..z9 on stack */
float _Complex clang_cf9_exhaust(float _Complex z1, float _Complex z2,
                                 float _Complex z3, float _Complex z4,
                                 float _Complex z5, float _Complex z6,
                                 float _Complex z7, float _Complex z8,
                                 float _Complex z9);

/* SysV x64 & ARM64: 4 double _Complex = 8 FP regs -> z5 spills to stack */
double _Complex clang_cd5_exhaust(double _Complex z1, double _Complex z2,
                                  double _Complex z3, double _Complex z4,
                                  double _Complex z5);

/* Reverse direction: implemented in slimcc, called by clang */
float _Complex slimcc_a64_hfa_exhaust(float lead,
                                      float _Complex z1, float _Complex z2,
                                      float _Complex z3, float _Complex z4,
                                      float tail);
float _Complex slimcc_cf9_exhaust(float _Complex z1, float _Complex z2,
                                  float _Complex z3, float _Complex z4,
                                  float _Complex z5, float _Complex z6,
                                  float _Complex z7, float _Complex z8,
                                  float _Complex z9);
int clang_call_slimcc_exhaust(void);

#endif
