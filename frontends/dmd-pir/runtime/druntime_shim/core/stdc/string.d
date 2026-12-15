module core.stdc.string;

extern (C) nothrow @nogc pure:

void* memcpy(void* s1, const(void)* s2, size_t n);
void* memmove(void* s1, const(void)* s2, size_t n);
void* memset(void* s, int c, size_t n);
int memcmp(const(void)* s1, const(void)* s2, size_t n);
void* memchr(const(void)* s, int c, size_t n);
char* strcpy(char* s1, const(char)* s2);
char* strncpy(char* s1, const(char)* s2, size_t n);
char* strcat(char* s1, const(char)* s2);
char* strncat(char* s1, const(char)* s2, size_t n);
int strcmp(const(char)* s1, const(char)* s2);
int strncmp(const(char)* s1, const(char)* s2, size_t n);
char* strchr(const(char)* s, int c);
char* strrchr(const(char)* s, int c);
char* strstr(const(char)* s1, const(char)* s2);
size_t strlen(const(char)* s);
char* strdup(const(char)* s);
char* strerror(int errnum);
