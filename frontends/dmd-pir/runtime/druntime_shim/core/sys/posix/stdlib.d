module core.sys.posix.stdlib;

public import core.stdc.stdlib : getenv;

extern (C) nothrow @nogc:

int setenv(const(char)* name, const(char)* value, int overwrite);
int unsetenv(const(char)* name);
char* realpath(const(char)* path, char* resolved_path);
