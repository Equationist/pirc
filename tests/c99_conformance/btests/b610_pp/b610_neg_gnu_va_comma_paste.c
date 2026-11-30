/* C99 §6.10.3.3: GNU , ## __VA_ARGS__ is not ISO C99 */
int sink(const char *fmt, ...);
#define LOG(fmt, ...) sink(fmt, ## __VA_ARGS__)
int f(void) {
    return LOG("hello");
}
