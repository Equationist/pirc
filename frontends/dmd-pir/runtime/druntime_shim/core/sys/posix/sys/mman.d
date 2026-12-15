module core.sys.posix.sys.mman;

enum PROT_NONE  = 0x0;
enum PROT_READ  = 0x1;
enum PROT_WRITE = 0x2;
enum PROT_EXEC  = 0x4;

enum MAP_SHARED  = 0x01;
enum MAP_PRIVATE = 0x02;
enum void* MAP_FAILED = cast(void*)-1;

extern (C) nothrow @nogc:

void* mmap(void* addr, size_t len, int prot, int flags, int fd, long offset);
int munmap(void* addr, size_t len);
