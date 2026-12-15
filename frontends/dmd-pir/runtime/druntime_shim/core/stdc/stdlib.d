module core.stdc.stdlib;

enum EXIT_SUCCESS = 0;
enum EXIT_FAILURE = 1;

alias _compare_fp_t = extern (C) int function(const(void)*, const(void)*);
alias _atexit_fp_t = extern (C) void function() nothrow;

extern (C) nothrow @nogc
{
    void* malloc(size_t size);
    void* calloc(size_t nmemb, size_t size);
    void* realloc(void* ptr, size_t size);
    void free(void* ptr);
    void* alloca(size_t size);
    void exit(int status);
    void abort();
    int atexit(_atexit_fp_t func);
    char* getenv(const(char)* name);
    int system(const(char)* command);
    int atoi(const(char)* nptr);
    long atol(const(char)* nptr);
    long strtol(const(char)* nptr, char** endptr, int base);
    ulong strtoul(const(char)* nptr, char** endptr, int base);
    long strtoll(const(char)* nptr, char** endptr, int base);
    ulong strtoull(const(char)* nptr, char** endptr, int base);
    double strtod(const(char)* nptr, char** endptr);
    float strtof(const(char)* nptr, char** endptr);
    pragma(mangle, "strtod") real strtold(const(char)* nptr, char** endptr);
    void qsort(void* base, size_t nmemb, size_t size, _compare_fp_t compar);
    void* bsearch(const(void)* key, const(void)* base, size_t nmemb, size_t size, _compare_fp_t compar);
    int abs(int j);
}
