module core.stdc.math;

enum double HUGE_VAL = double.infinity;
enum float HUGE_VALF = float.infinity;
enum real HUGE_VALL = real.infinity;

extern (C) nothrow @nogc pure @trusted:

double sin(double x);
double cos(double x);
double tan(double x);
double sqrt(double x);
double fabs(double x);
double floor(double x);
double ceil(double x);
double round(double x);
double trunc(double x);
double log(double x);
double log2(double x);
double log10(double x);
double exp(double x);
double expm1(double x);
double exp2(double x);
double pow(double x, double y);
double fmod(double x, double y);
double ldexp(double x, int exp);
double frexp(double x, int* exp);
double copysign(double x, double y);
double fmin(double x, double y);
double fmax(double x, double y);
double fma(double x, double y, double z);
float fmaf(float x, float y, float z);

pragma(mangle, "tan") real tanl(real x);
pragma(mangle, "round") real roundl(real x);
pragma(mangle, "floor") real floorl(real x);
pragma(mangle, "ceil") real ceill(real x);
pragma(mangle, "trunc") real truncl(real x);
pragma(mangle, "log") real logl(real x);
pragma(mangle, "log2") real log2l(real x);
pragma(mangle, "log10") real log10l(real x);
pragma(mangle, "pow") real powl(real x, real y);
pragma(mangle, "exp") real expl(real x);
pragma(mangle, "expm1") real expm1l(real x);
pragma(mangle, "exp2") real exp2l(real x);
pragma(mangle, "copysign") real copysignl(real x, real y);
pragma(mangle, "fmod") real fmodl(real x, real y);
pragma(mangle, "fma") real fmal(real x, real y, real z);

int __dmd_pir_isnan(double x);
int __dmd_pir_isinf(double x);
int __dmd_pir_isfinite(double x);

bool isnan(double x) { return __dmd_pir_isnan(x) != 0; }
bool isinf(double x) { return __dmd_pir_isinf(x) != 0; }
bool isfinite(double x) { return __dmd_pir_isfinite(x) != 0; }
