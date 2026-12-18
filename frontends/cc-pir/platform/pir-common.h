/*
 * Shared PIR platform driver helpers for cc-pir.
 *
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */
#ifndef CC_PIR_PLATFORM_COMMON_H
#define CC_PIR_PLATFORM_COMMON_H

#include "slimcc.h"
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__FreeBSD__) || defined(__NetBSD__)
#include <sys/types.h>
#include <sys/sysctl.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

static char *resolve_self_dir(void) {
  static char *cached;
  if (cached)
    return cached;
#ifdef PATH_MAX
  char buf[PATH_MAX];
#else
  char buf[4096];
#endif
#if defined(__APPLE__)
  uint32_t sz = (uint32_t)sizeof(buf);
  if (_NSGetExecutablePath(buf, &sz) == 0) {
    char resolved[sizeof(buf)];
    const char *p = realpath(buf, resolved) ? resolved : buf;
    cached = strdup(dirname(strdup(p)));
    return cached;
  }
#elif defined(__linux__)
  ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    cached = strdup(dirname(strdup(buf)));
    return cached;
  }
#elif defined(__FreeBSD__)
  {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1 };
    size_t sz = sizeof(buf);
    if (sysctl(mib, 4, buf, &sz, NULL, 0) == 0 && sz > 0) {
      buf[sizeof(buf) - 1] = '\0';
      char resolved[sizeof(buf)];
      const char *p = realpath(buf, resolved) ? resolved : buf;
      cached = strdup(dirname(strdup(p)));
      return cached;
    }
  }
  {
    ssize_t n = readlink("/proc/curproc/file", buf, sizeof(buf) - 1);
    if (n > 0) {
      buf[n] = '\0';
      cached = strdup(dirname(strdup(buf)));
      return cached;
    }
  }
#elif defined(__NetBSD__)
#  ifdef KERN_PROC_PATHNAME
  {
    int mib[4] = { CTL_KERN, KERN_PROC_ARGS, -1, KERN_PROC_PATHNAME };
    size_t sz = sizeof(buf);
    if (sysctl(mib, 4, buf, &sz, NULL, 0) == 0 && sz > 0) {
      buf[sizeof(buf) - 1] = '\0';
      char resolved[sizeof(buf)];
      const char *p = realpath(buf, resolved) ? resolved : buf;
      cached = strdup(dirname(strdup(p)));
      return cached;
    }
  }
#  endif
  {
    ssize_t n = readlink("/proc/curproc/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
      buf[n] = '\0';
      cached = strdup(dirname(strdup(buf)));
      return cached;
    }
  }
#elif defined(__DragonFly__)
  {
    ssize_t n = readlink("/proc/curproc/file", buf, sizeof(buf) - 1);
    if (n > 0) {
      buf[n] = '\0';
      cached = strdup(dirname(strdup(buf)));
      return cached;
    }
  }
#elif defined(_WIN32)
  {
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)sizeof(buf));
    if (n > 0 && n < (DWORD)sizeof(buf)) {
      buf[n] = '\0';
      char *slash = strrchr(buf, '\\');
      char *fslash = strrchr(buf, '/');
      if (fslash && (!slash || fslash > slash))
        slash = fslash;
      if (slash) {
        *slash = '\0';
        cached = strdup(buf);
      } else {
        cached = strdup(".");
      }
      return cached;
    }
  }
#endif
#if !defined(_WIN32)
  /* OpenBSD and generic POSIX fallback: resolve argv0 directly or via PATH. */
  if (argv0 && argv0[0]) {
    if (strchr(argv0, '/')) {
      if (realpath(argv0, buf)) {
        cached = strdup(dirname(strdup(buf)));
        return cached;
      }
    } else {
      const char *path_env = getenv("PATH");
      if (path_env && path_env[0]) {
        const char *p = path_env;
        while (*p) {
          const char *colon = strchr(p, ':');
          size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
          char *cand = dlen ? format("%.*s/%s", (int)dlen, p, argv0)
                            : format("./%s", argv0);
          if (access(cand, X_OK) == 0) {
            const char *res = realpath(cand, buf) ? buf : cand;
            cached = strdup(dirname(strdup(res)));
            return cached;
          }
          if (!colon)
            break;
          p = colon + 1;
        }
      }
    }
  }
#endif
  cached = strdup(dirname(strdup(argv0 ? argv0 : ".")));
  return cached;
}

static const char *resolve_pirc(void) {
  if (opt_pirc && opt_pirc[0])
    return opt_pirc;
  const char *env = getenv("PIRC");
  if (env && env[0])
    return env;

  /* Try sibling pirc (release tarball bin/) or ../../build/pirc (in-tree) */
  char *dir = resolve_self_dir();
  char *cand = format("%s/pirc", dir);
  if (file_exists(cand))
    return cand;
  cand = format("%s/../../build/pirc", dir);
  if (file_exists(cand))
    return cand;
  return "pirc";
}

static char *resolve_slimcc_headers(void) {
  char *dir = resolve_self_dir();
  char *hdr_dir = format("%s/slimcc_headers", dir);
  if (file_exists(hdr_dir))
    return hdr_dir;
  hdr_dir = format("%s/../lib/cc-pir/slimcc_headers", dir);
  if (file_exists(hdr_dir))
    return hdr_dir;
  if (file_exists("slimcc_headers"))
    return "slimcc_headers";
  if (file_exists("frontends/cc-pir/slimcc_headers"))
    return "frontends/cc-pir/slimcc_headers";
  error("can't find built-in headers");
}

static const char *pir_host_os_name(void) {
#if defined(__APPLE__)
  return "macos";
#elif defined(__FreeBSD__)
  return "freebsd";
#elif defined(__OpenBSD__)
  return "openbsd";
#elif defined(__NetBSD__)
  return "netbsd";
#elif defined(__DragonFly__)
  return "dragonfly";
#elif defined(_WIN32)
  return "windows";
#elif defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

static const char *pir_effective_triple(void) {
  if (pir_tinfo.loaded && pir_tinfo.canon_triple[0])
    return pir_tinfo.canon_triple;
  if (opt_pir_target && opt_pir_target[0])
    return opt_pir_target;
  return pir_default_host_target();
}

static const char *pir_effective_os(const char *host_default) {
  if (pir_tinfo.loaded && pir_tinfo.os[0])
    return pir_tinfo.os;
  if (opt_pir_target) {
    if (strstr(opt_pir_target, "darwin") || strstr(opt_pir_target, "macos"))
      return "macos";
    if (strstr(opt_pir_target, "linux"))
      return "linux";
    if (strstr(opt_pir_target, "windows") || strstr(opt_pir_target, "mingw"))
      return "windows";
    if (strstr(opt_pir_target, "freebsd"))
      return "freebsd";
    if (strstr(opt_pir_target, "openbsd"))
      return "openbsd";
    if (strstr(opt_pir_target, "netbsd"))
      return "netbsd";
    if (strstr(opt_pir_target, "dragonfly"))
      return "dragonfly";
    if (strstr(opt_pir_target, "elf") || strstr(opt_pir_target, "eabi") ||
        strstr(opt_pir_target, "none") || strstr(opt_pir_target, "wasm"))
      return "baremetal";
  }
  return host_default;
}

static void pir_common_init_cc1(const char *host_default) {
  const char *os = pir_effective_os(host_default);
  if (strcmp(os, "macos") == 0) {
    define_macro("__APPLE__", "1");
    define_macro("__MACH__", "1");
    define_macro("__APPLE_CC__", "6000");
    define_macro("__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__", "140000");
    define_macro("__DARWIN_C_LEVEL", "200809L");
    define_macro("__DYNAMIC__", "1");
    define_macro("__PIC__", "2");
    define_macro("__pic__", "2");
    /* Prevent macOS SDK headers from trying to use clang blocks/availability/inline asm tricks */
    define_macro("__NO_INLINE__", "1");
    define_macro("__DARWIN_NO_LONG_LONG", "0");
    /* macOS 15+ <math.h> unconditionally declares _Float16 prototypes */
    define_macro("_Float16", "float");
  } else if (strcmp(os, "linux") == 0) {
    define_macro("__ELF__", "1");
    define_macro("__linux__", "1");
    define_macro("__linux", "1");
    define_macro("__gnu_linux__", "1");
    define_macro("__unix__", "1");
    define_macro("__unix", "1");
    if (!is_iso_std) {
      define_macro("linux", "1");
      define_macro("unix", "1");
    }
    define_macro("__PIC__", "2");
    define_macro("__pic__", "2");
    define_macro("__NO_INLINE__", "1");
  } else if (strcmp(os, "windows") == 0) {
    define_macro("_WIN32", "1");
    if (pir_ptr_size() == 8)
      define_macro("_WIN64", "1");
    define_macro("__NO_INLINE__", "1");
  } else if (strcmp(os, "freebsd") == 0) {
    define_macro("__ELF__", "1");
    define_macro("__FreeBSD__", "14");
    define_macro("__unix__", "1");
    if (!is_iso_std)
      define_macro("unix", "1");
    define_macro("__PIC__", "2");
    define_macro("__pic__", "2");
    define_macro("__NO_INLINE__", "1");
  } else if (strcmp(os, "openbsd") == 0) {
    define_macro("__ELF__", "1");
    define_macro("__OpenBSD__", "1");
    define_macro("__unix__", "1");
    if (!is_iso_std)
      define_macro("unix", "1");
    define_macro("__PIC__", "2");
    define_macro("__pic__", "2");
    define_macro("__NO_INLINE__", "1");
  } else if (strcmp(os, "netbsd") == 0) {
    define_macro("__ELF__", "1");
    define_macro("__NetBSD__", "1");
    define_macro("__unix__", "1");
    if (!is_iso_std)
      define_macro("unix", "1");
    define_macro("__PIC__", "2");
    define_macro("__pic__", "2");
    define_macro("__NO_INLINE__", "1");
  } else {
    if (pir_tinfo.loaded && strcmp(pir_tinfo.obj_format, "elf") == 0)
      define_macro("__ELF__", "1");
    define_macro("__NO_INLINE__", "1");
  }

  init_ty_for_target();
}

void run_assembler(const char *input, const char *output) {
  StringArray arr = {0};
  strarray_push(&arr, resolve_pirc());
  if (opt_pir_target && opt_pir_target[0] && strcmp(opt_pir_target, "generic") != 0) {
    strarray_push(&arr, "--target");
    strarray_push(&arr, opt_pir_target);
  }
  if (opt_pir_caps && opt_pir_caps[0]) {
    strarray_push(&arr, "--caps");
    strarray_push(&arr, opt_pir_caps);
  }
  strarray_push(&arr, opt_pir_opt_level == 0 ? "-O0" : opt_pir_opt_level == 1 ? "-O1" : opt_pir_opt_level == 2 ? "-O2" : "-O3");
  strarray_push(&arr, "-c");
  strarray_push(&arr, input);
  strarray_push(&arr, "-o");
  strarray_push(&arr, output);
  strarray_push(&arr, NULL);
  run_subprocess(arr.data);
}

#endif
