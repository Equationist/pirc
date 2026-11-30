/* C99 §6.6p6: Complex expression not permitted in ICE */
#include <complex.h>
enum { X = (int)(1.0 + 2.0 * I) };
