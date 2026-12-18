module core.sys.posix.unistd;

alias ssize_t = ptrdiff_t;
alias off_t = long;
alias pid_t = int;

extern (C) nothrow @nogc:

pragma(mangle, "__dmd_pir_close")     int close(int fd);
pragma(mangle, "__dmd_pir_read")      ssize_t read(int fd, void* buf, size_t count);
pragma(mangle, "__dmd_pir_write")     ssize_t write(int fd, const(void)* buf, size_t count);
pragma(mangle, "__dmd_pir_unlink")    int unlink(const(char)* path);
pragma(mangle, "__dmd_pir_rmdir")     int rmdir(const(char)* path);
pragma(mangle, "__dmd_pir_isatty")    int isatty(int fd);
pragma(mangle, "__dmd_pir_getcwd")    char* getcwd(char* buf, size_t size);
pragma(mangle, "__dmd_pir_ftruncate") int ftruncate(int fd, off_t length);
pragma(mangle, "__dmd_pir_getpid")    pid_t getpid();
pragma(mangle, "__dmd_pir_access")    int access(const(char)* path, int mode);
enum STDIN_FILENO = 0;
enum STDOUT_FILENO = 1;
enum STDERR_FILENO = 2;

enum F_OK = 0;
enum R_OK = 4;
enum W_OK = 2;
enum X_OK = 1;
