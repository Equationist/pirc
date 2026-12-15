module core.sys.posix.fcntl;

public import core.sys.posix.sys.stat;

enum O_RDONLY = 0x0000;
enum O_WRONLY = 0x0001;
enum O_RDWR   = 0x0002;
enum O_CREAT  = 0x0100;
enum O_TRUNC  = 0x0200;
enum O_APPEND = 0x0400;

extern (C) nothrow @nogc:

pragma(mangle, "__dmd_pir_open") int open(const(char)* path, int flags, ...);
