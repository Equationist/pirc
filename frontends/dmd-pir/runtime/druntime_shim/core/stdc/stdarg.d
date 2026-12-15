module core.stdc.stdarg;

alias va_list = char*;

@nogc nothrow:

void va_start(T)(out va_list ap, ref T parmn) @trusted;

void va_end(va_list ap) @trusted
{
}

void va_copy(out va_list dest, va_list src) @trusted
{
    dest = src;
}

T va_arg(T)(ref va_list ap) @trusted
{
    auto p = cast(T*)ap;
    ap += (T.sizeof + size_t.sizeof - 1) & ~(size_t.sizeof - 1);
    return *p;
}
