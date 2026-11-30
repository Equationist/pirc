/* C99 §6.10.3p5: __VA_ARGS__ only permitted in variadic macro */
#define BAD(x) __VA_ARGS__
int x;
