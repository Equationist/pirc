#ifndef _SLIMCC_PLAT_LINUX_SYS_CDEFS_H
#define _SLIMCC_PLAT_LINUX_SYS_CDEFS_H

#include_next <sys/cdefs.h>

#ifndef __ASMNAME
# define __ASMNAME(cname) __ASMNAME2(__USER_LABEL_PREFIX__, cname)
# define __ASMNAME2(prefix, cname) __STRING(prefix) cname
#endif

#ifndef __REDIRECT
# define __REDIRECT(name, proto, alias) name proto __asm__(__ASMNAME(#alias))
#endif

#ifndef __REDIRECT_NTH
# ifdef __THROW
#  define __REDIRECT_NTH(name, proto, alias) name proto __asm__(__ASMNAME(#alias)) __THROW
# else
#  define __REDIRECT_NTH(name, proto, alias) name proto __asm__(__ASMNAME(#alias))
# endif
#endif

#ifndef __REDIRECT_NTHNL
# ifdef __THROWNL
#  define __REDIRECT_NTHNL(name, proto, alias) name proto __asm__(__ASMNAME(#alias)) __THROWNL
# else
#  define __REDIRECT_NTHNL(name, proto, alias) name proto __asm__(__ASMNAME(#alias))
# endif
#endif

#endif
