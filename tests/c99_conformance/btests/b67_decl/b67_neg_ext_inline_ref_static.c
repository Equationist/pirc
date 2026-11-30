/* C99 §6.7.4p3: External inline function cannot reference static object */
static int secret = 42;
inline int leak(void) { return secret; }
