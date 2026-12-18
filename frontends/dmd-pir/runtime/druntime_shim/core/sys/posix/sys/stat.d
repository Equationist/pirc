module core.sys.posix.sys.stat;

alias mode_t = uint;
alias off_t = long;

struct stat_t
{
    uint st_mode;
    uint _pad;
    long st_size;
    long st_mtime;
}

enum S_IFMT   = 0xF000u;
enum S_IFDIR  = 0x4000u;
enum S_IFREG  = 0x8000u;
enum S_IFLNK  = 0xA000u;

enum S_IRUSR  = 0x100u;
enum S_IWUSR  = 0x080u;
enum S_IXUSR  = 0x040u;
enum S_IRWXU  = 0x1C0u;
enum S_IRGRP  = 0x020u;
enum S_IWGRP  = 0x010u;
enum S_IXGRP  = 0x008u;
enum S_IRWXG  = 0x038u;
enum S_IROTH  = 0x004u;
enum S_IWOTH  = 0x002u;
enum S_IXOTH  = 0x001u;
enum S_IRWXO  = 0x007u;

bool S_ISDIR(uint m) pure nothrow @nogc @safe { return (m & S_IFMT) == S_IFDIR; }
bool S_ISREG(uint m) pure nothrow @nogc @safe { return (m & S_IFMT) == S_IFREG; }
bool S_ISLNK(uint m) pure nothrow @nogc @safe { return (m & S_IFMT) == S_IFLNK; }

extern (C) nothrow @nogc:

pragma(mangle, "__dmd_pir_stat")  int stat(const(char)* path, stat_t* buf);
pragma(mangle, "__dmd_pir_lstat") int lstat(const(char)* path, stat_t* buf);
pragma(mangle, "__dmd_pir_fstat") int fstat(int fd, stat_t* buf);
pragma(mangle, "__dmd_pir_mkdir") int mkdir(const(char)* path, mode_t mode);
