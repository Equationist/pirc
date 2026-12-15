module core.stdc.stdio;

import core.stdc.stdarg : va_list;

struct FILE {}

enum SEEK_SET = 0;
enum SEEK_CUR = 1;
enum SEEK_END = 2;
enum EOF = -1;

extern (C) nothrow @nogc @trusted
{
    FILE* __dmd_pir_stdin();
    FILE* __dmd_pir_stdout();
    FILE* __dmd_pir_stderr();

    FILE* fopen(const(char)* filename, const(char)* mode);
    FILE* fdopen(int fd, const(char)* mode);
    int fclose(FILE* stream);
    int fflush(FILE* stream);
    size_t fread(void* ptr, size_t size, size_t nmemb, FILE* stream);
    size_t fwrite(const(void)* ptr, size_t size, size_t nmemb, FILE* stream);
    int fseek(FILE* stream, long offset, int whence);
    long ftell(FILE* stream);
    int fputc(int c, FILE* stream);
    int putc(int c, FILE* stream);
    int fputs(const(char)* s, FILE* stream);
    int putchar(int c);
    int puts(const(char)* s);
    int printf(const(char)* fmt, ...);
    int fprintf(FILE* stream, const(char)* fmt, ...);
    int sprintf(char* s, const(char)* fmt, ...);
    int snprintf(char* s, size_t n, const(char)* fmt, ...);
    int vprintf(const(char)* fmt, va_list ap);
    int vfprintf(FILE* stream, const(char)* fmt, va_list ap);
    int vsprintf(char* s, const(char)* fmt, va_list ap);
    int vsnprintf(char* s, size_t n, const(char)* fmt, va_list ap);
    int sscanf(const(char)* s, const(char)* fmt, ...);
    int remove(const(char)* filename);
    int rename(const(char)* oldname, const(char)* newname);
    int fileno(FILE* stream);
    void perror(const(char)* s);
}

@property FILE* stdin() nothrow @nogc @trusted { return __dmd_pir_stdin(); }
@property FILE* stdout() nothrow @nogc @trusted { return __dmd_pir_stdout(); }
@property FILE* stderr() nothrow @nogc @trusted { return __dmd_pir_stderr(); }
