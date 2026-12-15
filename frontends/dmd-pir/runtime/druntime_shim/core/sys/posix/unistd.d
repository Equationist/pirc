module core.sys.posix.unistd;

alias ssize_t = ptrdiff_t;
alias off_t = long;
alias pid_t = int;

extern (C) nothrow @nogc:

int close(int fd);
ssize_t read(int fd, void* buf, size_t count);
ssize_t write(int fd, const(void)* buf, size_t count);
int unlink(const(char)* path);
int rmdir(const(char)* path);
int isatty(int fd);
char* getcwd(char* buf, size_t size);
int ftruncate(int fd, off_t length);
pid_t getpid();
int access(const(char)* path, int mode);
enum STDIN_FILENO = 0;
enum STDOUT_FILENO = 1;
enum STDERR_FILENO = 2;

enum F_OK = 0;
enum R_OK = 4;
enum W_OK = 2;
enum X_OK = 1;
