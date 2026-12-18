/*
 * Linux (aarch64-unknown-linux-gnu / x86_64-unknown-linux-gnu) platform driver
 * for cc-pir.
 *
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Adapted from slimcc (Copyright (c) 2019 Rui Ueyama;
 * Copyright (c) 2023-2026 Hsiang-Ying Fu; MIT License).
 */
#include "pir-common.h"

static const char *linux_multiarch_dir(void) {
  const char *arch = (pir_tinfo.loaded && pir_tinfo.arch[0]) ? pir_tinfo.arch : NULL;
  const char *t = opt_pir_target;

  if (arch) {
    if (strcmp(arch, "x86_64") == 0)      return "x86_64-linux-gnu";
    if (strcmp(arch, "aarch64") == 0)     return "aarch64-linux-gnu";
    if (strcmp(arch, "riscv64") == 0)     return "riscv64-linux-gnu";
    if (strcmp(arch, "riscv32") == 0)     return "riscv32-linux-gnu";
    if (strcmp(arch, "ppc64le") == 0)     return "powerpc64le-linux-gnu";
    if (strcmp(arch, "ppc64") == 0)       return "powerpc64-linux-gnu";
    if (strcmp(arch, "ppc32") == 0)       return "powerpc-linux-gnu";
    if (strcmp(arch, "s390x") == 0)       return "s390x-linux-gnu";
    if (strcmp(arch, "loongarch64") == 0) return "loongarch64-linux-gnu";
    if (strcmp(arch, "mips64el") == 0)    return "mips64el-linux-gnuabi64";
    if (strcmp(arch, "mips64") == 0)      return "mips64-linux-gnuabi64";
    if (strcmp(arch, "mipsel") == 0)      return "mipsel-linux-gnu";
    if (strcmp(arch, "mips") == 0)        return "mips-linux-gnu";
    if (strcmp(arch, "i386") == 0 || strcmp(arch, "i686") == 0 || strcmp(arch, "x86") == 0)
      return "i386-linux-gnu";
    if (strcmp(arch, "arm") == 0 || strncmp(arch, "armv", 4) == 0 || strncmp(arch, "thumb", 5) == 0)
      return (pir_tinfo.abi[0] && strstr(pir_tinfo.abi, "hf")) ? "arm-linux-gnueabihf" : "arm-linux-gnueabi";
    if (strcmp(arch, "sparc64") == 0)     return "sparc64-linux-gnu";
    if (strcmp(arch, "sparc") == 0 || strcmp(arch, "sparc32") == 0)
      return "sparc-linux-gnu";
    if (strcmp(arch, "m68k") == 0)        return "m68k-linux-gnu";
    return format("%s-linux-gnu", arch);
  }
  if (t) {
    if (strncmp(t, "x86_64", 6) == 0 || strncmp(t, "amd64", 5) == 0) return "x86_64-linux-gnu";
    if (strncmp(t, "aarch64", 7) == 0 || strncmp(t, "arm64", 5) == 0) return "aarch64-linux-gnu";
    if (strncmp(t, "riscv64", 7) == 0) return "riscv64-linux-gnu";
    if (strncmp(t, "riscv32", 7) == 0) return "riscv32-linux-gnu";
    if (strncmp(t, "powerpc64le", 11) == 0 || strncmp(t, "ppc64le", 7) == 0) return "powerpc64le-linux-gnu";
    if (strncmp(t, "powerpc64", 9) == 0 || strncmp(t, "ppc64", 5) == 0) return "powerpc64-linux-gnu";
    if (strncmp(t, "powerpc", 7) == 0 || strncmp(t, "ppc32", 5) == 0) return "powerpc-linux-gnu";
    if (strncmp(t, "s390x", 5) == 0) return "s390x-linux-gnu";
    if (strncmp(t, "loongarch64", 11) == 0) return "loongarch64-linux-gnu";
    if (strncmp(t, "mips64el", 8) == 0) return "mips64el-linux-gnuabi64";
    if (strncmp(t, "mips64", 6) == 0) return "mips64-linux-gnuabi64";
    if (strncmp(t, "mipsel", 6) == 0) return "mipsel-linux-gnu";
    if (strncmp(t, "mips", 4) == 0) return "mips-linux-gnu";
    if (strncmp(t, "i386", 4) == 0 || strncmp(t, "i686", 4) == 0) return "i386-linux-gnu";
    if (strncmp(t, "arm", 3) == 0 || strncmp(t, "thumb", 5) == 0)
      return strstr(t, "hf") ? "arm-linux-gnueabihf" : "arm-linux-gnueabi";
    if (strncmp(t, "sparc64", 7) == 0) return "sparc64-linux-gnu";
    if (strncmp(t, "sparc", 5) == 0) return "sparc-linux-gnu";
    if (strncmp(t, "m68k", 4) == 0) return "m68k-linux-gnu";
  }
  return is_x64_pir_target() ? "x86_64-linux-gnu" : "aarch64-linux-gnu";
}

void platform_init_driver(void) {
  default_as = resolve_pirc();
  dumpmachine_str = pir_effective_triple();
}

void platform_init_cc1(void) {
  pir_common_init_cc1(pir_host_os_name());
}

void platform_stdinc_paths(StringArray *paths) {
  char *hdr_dir = resolve_slimcc_headers();
  const char *host_os = pir_host_os_name();
  const char *os = pir_effective_os(host_os);

  if (strcmp(os, "linux") == 0) {
    char *linux_fix = format("%s/platform_fix/linux", hdr_dir);
    if (file_exists(linux_fix))
      add_include_path(paths, linux_fix);
    add_include_path(paths, format("%s/include", hdr_dir));

    if (strcmp(host_os, "linux") == 0 || (opt_isysroot && opt_isysroot[0])) {
      const char *root = (opt_isysroot && opt_isysroot[0]) ? opt_isysroot : "";
      const char *multiarch = linux_multiarch_dir();

      char *p_local = format("%s/usr/local/include", root);
      if (file_exists(p_local))
        add_include_path(paths, p_local);

      char *p_ma = format("%s/usr/include/%s", root, multiarch);
      if (file_exists(p_ma))
        add_include_path(paths, p_ma);

      add_include_path(paths, format("%s/usr/include", root));
    }
    return;
  }

  /* Native BSD / other POSIX host targeting its own OS. */
  if (strcmp(os, host_os) == 0 && strcmp(os, "unknown") != 0) {
    add_include_path(paths, format("%s/include", hdr_dir));
    const char *root = (opt_isysroot && opt_isysroot[0]) ? opt_isysroot : "";
    char *p_local = format("%s/usr/local/include", root);
    if (file_exists(p_local))
      add_include_path(paths, p_local);
    add_include_path(paths, format("%s/usr/include", root));
    return;
  }

  /* Cross-targeting a different OS: avoid host /usr/include. */
  if (strcmp(os, "macos") == 0) {
    char *mac_fix = format("%s/platform_fix/macos_arm64", hdr_dir);
    if (file_exists(mac_fix))
      add_include_path(paths, mac_fix);
  }
  add_include_path(paths, format("%s/include", hdr_dir));
  if (opt_isysroot && opt_isysroot[0])
    add_include_path(paths, format("%s/usr/include", opt_isysroot));
}

void platform_search_dirs(StringArray *paths) {
  const char *host_os = pir_host_os_name();
  const char *os = pir_effective_os(host_os);

  if (strcmp(os, "linux") == 0 && (strcmp(host_os, "linux") == 0 || (opt_isysroot && opt_isysroot[0]))) {
    const char *root = (opt_isysroot && opt_isysroot[0]) ? opt_isysroot : "";
    const char *multiarch = linux_multiarch_dir();

    char *cands[4];
    cands[0] = format("%s/usr/lib/%s", root, multiarch);
    cands[1] = format("%s/usr/local/lib", root);
    cands[2] = format("%s/usr/lib", root);
    cands[3] = format("%s/lib", root);
    for (int i = 0; i < 4; i++) {
      if (file_exists(cands[i]))
        strarray_push(paths, cands[i]);
    }
    return;
  }

  if (strcmp(os, host_os) == 0 && strcmp(os, "unknown") != 0) {
    const char *root = (opt_isysroot && opt_isysroot[0]) ? opt_isysroot : "";
    char *cands[3];
    cands[0] = format("%s/usr/local/lib", root);
    cands[1] = format("%s/usr/lib", root);
    cands[2] = format("%s/lib", root);
    for (int i = 0; i < 3; i++) {
      if (file_exists(cands[i]))
        strarray_push(paths, cands[i]);
    }
    return;
  }

  if (opt_isysroot && opt_isysroot[0]) {
    char *p1 = format("%s/usr/lib", opt_isysroot);
    if (file_exists(p1))
      strarray_push(paths, p1);
    char *p2 = format("%s/lib", opt_isysroot);
    if (file_exists(p2))
      strarray_push(paths, p2);
  }
}

void run_host_assembler(const char *input, const char *output, bool preprocess,
                        StringArray *extra_args) {
  StringArray arr = {0};
  strarray_push(&arr, "cc");
  if (opt_isysroot && opt_isysroot[0]) {
    strarray_push(&arr, "--sysroot");
    strarray_push(&arr, opt_isysroot);
  }
  if (preprocess && extra_args) {
    for (int i = 0; i < extra_args->len; i++)
      strarray_push(&arr, extra_args->data[i]);
  }
  strarray_push(&arr, "-c");
  strarray_push(&arr, input);
  strarray_push(&arr, "-o");
  strarray_push(&arr, output);
  strarray_push(&arr, NULL);
  run_subprocess(arr.data);
}

void run_linker(StringArray *paths, StringArray *inputs, const char *output) {
  StringArray arr = {0};
  strarray_push(&arr, "cc");
  if (opt_isysroot && opt_isysroot[0]) {
    strarray_push(&arr, "--sysroot");
    strarray_push(&arr, opt_isysroot);
  }
  strarray_push(&arr, "-o");
  strarray_push(&arr, output);

  for (int i = 0; i < opt_ld_flags.len; i++)
    strarray_push(&arr, opt_ld_flags.data[i]);

  for (int i = 0; i < paths->len; i++) {
    strarray_push(&arr, "-L");
    strarray_push(&arr, paths->data[i]);
  }
  for (int i = 0; i < inputs->len; i++)
    strarray_push(&arr, inputs->data[i]);

  if (opt_pthread)
    strarray_push(&arr, "-lpthread");

  strarray_push(&arr, NULL);
  run_subprocess(arr.data);
}
