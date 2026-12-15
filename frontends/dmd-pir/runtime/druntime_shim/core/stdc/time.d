module core.stdc.time;

alias time_t = long;
alias clock_t = long;

struct tm
{
    int tm_sec;
    int tm_min;
    int tm_hour;
    int tm_mday;
    int tm_mon;
    int tm_year;
    int tm_wday;
    int tm_yday;
    int tm_isdst;
    long tm_gmtoff;
    const(char)* tm_zone;
}

extern (C) nothrow @nogc:

time_t time(time_t* timer);
char* ctime(const(time_t)* timer);
char* asctime(const(tm)* timeptr);
tm* localtime(const(time_t)* timer);
tm* gmtime(const(time_t)* timer);
size_t strftime(char* s, size_t maxsize, const(char)* format, const(tm)* timeptr);
