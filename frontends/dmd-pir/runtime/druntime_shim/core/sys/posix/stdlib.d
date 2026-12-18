module core.sys.posix.stdlib;

public import core.stdc.stdlib : getenv;

extern (C) nothrow @nogc:

pragma(mangle, "__dmd_pir_setenv")   int setenv(const(char)* name, const(char)* value, int overwrite);
pragma(mangle, "__dmd_pir_unsetenv") int unsetenv(const(char)* name);
pragma(mangle, "__dmd_pir_realpath") char* realpath(const(char)* path, char* resolved_path);
