module core.stdc.errno;

extern (C) nothrow @nogc @trusted int* __dmd_pir_errno_ptr();

@property int errno() nothrow @nogc @trusted { return *__dmd_pir_errno_ptr(); }
@property int errno(int v) nothrow @nogc @trusted { return (*__dmd_pir_errno_ptr() = v); }

enum EPERM   = 1;
enum ENOENT  = 2;
enum EINTR   = 4;
enum EIO     = 5;
enum EBADF   = 9;
enum ENOMEM  = 12;
enum EACCES  = 13;
enum EEXIST  = 17;
enum ENOTDIR = 20;
enum EISDIR  = 21;
enum EINVAL  = 22;
enum ERANGE  = 34;
