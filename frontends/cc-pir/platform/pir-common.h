/*
 * Shared PIR platform driver helpers for cc-pir.
 *
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */
#ifndef CC_PIR_PLATFORM_COMMON_H
#define CC_PIR_PLATFORM_COMMON_H

#include "slimcc.h"

static const char *resolve_pirc(void) {
  if (opt_pirc && opt_pirc[0])
    return opt_pirc;
  const char *env = getenv("PIRC");
  if (env && env[0])
    return env;

  /* Try ../../build/pirc relative to cc-pir binary */
  char *dir = dirname(strdup(argv0));
  char *cand = format("%s/../../build/pirc", dir);
  if (file_exists(cand))
    return cand;
  cand = format("%s/pirc", dir);
  if (file_exists(cand))
    return cand;
  return "pirc";
}

static char *resolve_slimcc_headers(void) {
  char *hdr_dir = format("%s/slimcc_headers", dirname(strdup(argv0)));
  if (!file_exists(hdr_dir)) {
    if (file_exists("slimcc_headers"))
      hdr_dir = "slimcc_headers";
    else if (file_exists("frontends/cc-pir/slimcc_headers"))
      hdr_dir = "frontends/cc-pir/slimcc_headers";
    else
      error("can't find built-in headers");
  }
  return hdr_dir;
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
    define_macro("__FreeBSD__", "1");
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
  strarray_push(&arr, "--target");
  strarray_push(&arr, opt_pir_target);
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
