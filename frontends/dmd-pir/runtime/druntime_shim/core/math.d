module core.math;

extern (C) nothrow @nogc pure @trusted
{
    pragma(mangle, "sin") double _c_sin(double x);
    pragma(mangle, "cos") double _c_cos(double x);
    pragma(mangle, "tan") double _c_tan(double x);
    pragma(mangle, "sqrt") double _c_sqrt(double x);
    pragma(mangle, "fabs") double _c_fabs(double x);
    pragma(mangle, "ldexp") double _c_ldexp(double x, int exp);
    pragma(mangle, "rint") double _c_rint(double x);
    pragma(mangle, "lrint") long _c_lrint(double x);
}

nothrow @nogc pure @safe:

real sin(real x) { return cast(real)_c_sin(cast(double)x); }
double sin(double x) { return _c_sin(x); }
float sin(float x) { return cast(float)_c_sin(cast(double)x); }

real cos(real x) { return cast(real)_c_cos(cast(double)x); }
double cos(double x) { return _c_cos(x); }
float cos(float x) { return cast(float)_c_cos(cast(double)x); }

real sqrt(real x) { return cast(real)_c_sqrt(cast(double)x); }
double sqrt(double x) { return _c_sqrt(x); }
float sqrt(float x) { return cast(float)_c_sqrt(cast(double)x); }

real fabs(real x) { return cast(real)_c_fabs(cast(double)x); }
double fabs(double x) { return _c_fabs(x); }
float fabs(float x) { return cast(float)_c_fabs(cast(double)x); }

real ldexp(real n, int exp) { return cast(real)_c_ldexp(cast(double)n, exp); }
double ldexp(double n, int exp) { return _c_ldexp(n, exp); }
float ldexp(float n, int exp) { return cast(float)_c_ldexp(cast(double)n, exp); }

real rint(real x) { return cast(real)_c_rint(cast(double)x); }
long rndtol(real x) { return _c_lrint(cast(double)x); }

real toPrec(T)(real x) { return cast(T)x; }
