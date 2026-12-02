#ifndef _SLIMCC_PLAT_MACOS_TARGETCONDITIONALS_H
#define _SLIMCC_PLAT_MACOS_TARGETCONDITIONALS_H

#if !defined(__GNUC__)
# define __GNUC__ 4
# define __GNUC_MINOR__ 2
# define __SLIMCC_FAKE_GNUC_TARGETCOND__
#endif

#include_next <TargetConditionals.h>

#ifdef __SLIMCC_FAKE_GNUC_TARGETCOND__
# undef __SLIMCC_FAKE_GNUC_TARGETCOND__
# undef __GNUC__
# undef __GNUC_MINOR__
#endif

#endif
