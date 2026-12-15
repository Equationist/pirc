module core.exception;

extern (C) nothrow @nogc pure @trusted
{
    void _d_oom_error();
}

void onOutOfMemoryError(void* pretend_sideffect = null) @trusted pure nothrow @nogc
{
    _d_oom_error();
}

class AssertError : Error
{
    @nogc @safe pure nothrow this(string msg, string file = __FILE__, size_t line = __LINE__, Throwable nextIn = null)
    {
        super(msg, file, line, nextIn);
    }
}

class RangeError : Error
{
    @nogc @safe pure nothrow this(string file = __FILE__, size_t line = __LINE__, Throwable nextIn = null)
    {
        super("Range violation", file, line, nextIn);
    }
}

class SwitchError : Error
{
    @nogc @safe pure nothrow this(string msg, string file = __FILE__, size_t line = __LINE__, Throwable nextIn = null)
    {
        super(msg, file, line, nextIn);
    }
}
