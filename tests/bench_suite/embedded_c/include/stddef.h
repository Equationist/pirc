#ifndef _EMB_STDDEF_H
#define _EMB_STDDEF_H

#if defined(__AVR__) || defined(__MSP430__)
typedef unsigned int size_t;
typedef int          ptrdiff_t;
#else
typedef unsigned int size_t;
typedef int          ptrdiff_t;
#endif

#ifndef NULL
#define NULL ((void *)0)
#endif

#endif /* _EMB_STDDEF_H */
