module core.sys.posix.dirent;

struct DIR {}

struct dirent
{
    ulong d_ino;
    ubyte d_type;
    char[256] d_name;
}

enum DT_UNKNOWN = 0;
enum DT_DIR     = 4;
enum DT_REG     = 8;
enum DT_LNK     = 10;

extern (C) nothrow @nogc:

pragma(mangle, "__dmd_pir_opendir")  DIR* opendir(const(char)* name);
pragma(mangle, "__dmd_pir_closedir") int closedir(DIR* dirp);
pragma(mangle, "__dmd_pir_readdir")  dirent* readdir(DIR* dirp);
