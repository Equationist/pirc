module core.stdc.fenv;
enum FE_TONEAREST = 0;
enum FE_DOWNWARD = 1;
enum FE_UPWARD = 2;
enum FE_TOWARDZERO = 3;
extern (C) nothrow @nogc
{
    int fesetround(int round);
    int fegetround();
}
