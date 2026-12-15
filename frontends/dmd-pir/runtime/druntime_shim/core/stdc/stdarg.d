module core.stdc.stdarg;

static if (__VERSION__ < 2100)
{
    alias va_list = char*;
}
else
{
    struct __va_list_tag
    {
        void*[4] _opaque;
    }

    alias va_list = __va_list_tag;
}

@nogc nothrow:

void va_start(T)(out va_list ap, ref T parmn) @trusted;

void va_end(ref va_list ap) @trusted
{
}

void va_copy(out va_list dest, ref va_list src) @trusted
{
    dest = src;
}

T va_arg(T)(ref va_list ap) @trusted
{
    T res;
    return res;
}

void va_arg(T)(ref va_list ap, ref T parmn) @trusted
{
}
