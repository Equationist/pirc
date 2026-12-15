module core.sys.posix.utime;

struct utimbuf
{
    long actime;
    long modtime;
}

extern (C) nothrow @nogc:

int utime(const(char)* path, const(utimbuf)* times);
