/*
 * Linux (aarch64-unknown-linux-gnu / x86_64-unknown-linux-gnu) platform driver
 * for slimcc-pir.
 *
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause AND MIT
 *
 * Adapted from slimcc (Copyright (c) 2019 Rui Ueyama;
 * Copyright (c) 2023-2026 Hsiang-Ying Fu; MIT License).
 */
#include "slimcc.h"

static const char *resolve_pirc(void) {
  if (opt_pirc && opt_pirc[0])
    return opt_pirc;
  const char *env = getenv("PIRC");
  if (env && env[0])
    return env;

  char *dir = dirname(strdup(argv0));
  char *cand = format("%s/../../build/pirc", dir);
  if (file_exists(cand))
    return cand;
  cand = format("%s/pirc", dir);
  if (file_exists(cand))
    return cand;
  return "pirc";
}

void platform_init_driver(void) {
  dumpmachine_str = is_x64_pir_target() ? "x86_64-linux-gnu" : "aarch64-linux-gnu";
  default_as = resolve_pirc();
}

void platform_init_cc1(void) {
  bool is_target_linux = !pir_tinfo.loaded || strcmp(pir_tinfo.os, "linux") == 0;
  if (is_target_linux) {
    define_macro("__ELF__", "1");
    define_macro("__linux__", "1");
    define_macro("__linux", "1");
    define_macro("__gnu_linux__", "1");
    if (!is_iso_std) {
      define_macro("linux", "1");
      define_macro("unix", "1");
    }
    define_macro("__PIC__", "2");
    define_macro("__pic__", "2");
    define_macro("__NO_INLINE__", "1");
  }

  if (is_ip16_pir_target())
    init_ty_ip16();
  else if (is_ilp32_pir_target())
    init_ty_ilp32();
  else if (is_llp64_pir_target())
    init_ty_llp64();
  else
    init_ty_lp64();
}

void platform_stdinc_paths(StringArray *paths) {
  char *hdr_dir = format("%s/slimcc_headers", dirname(strdup(argv0)));
  if (!file_exists(hdr_dir)) {
    if (file_exists("slimcc_headers"))
      hdr_dir = "slimcc_headers";
    else if (file_exists("frontends/slimcc-pir/slimcc_headers"))
      hdr_dir = "frontends/slimcc-pir/slimcc_headers";
    else
      error("can't find built-in headers");
  }

  char *linux_fix = format("%s/platform_fix/linux", hdr_dir);
  if (file_exists(linux_fix))
    add_include_path(paths, linux_fix);
  add_include_path(paths, format("%s/include", hdr_dir));

  const char *root = (opt_isysroot && opt_isysroot[0]) ? opt_isysroot : "";
  const char *multiarch = is_x64_pir_target() ? "x86_64-linux-gnu" : "aarch64-linux-gnu";

  char *p_local = format("%s/usr/local/include", root);
  if (file_exists(p_local))
    add_include_path(paths, p_local);

  char *p_ma = format("%s/usr/include/%s", root, multiarch);
  if (file_exists(p_ma))
    add_include_path(paths, p_ma);

  add_include_path(paths, format("%s/usr/include", root));
}

void platform_search_dirs(StringArray *paths) {
  const char *root = (opt_isysroot && opt_isysroot[0]) ? opt_isysroot : "";
  const char *multiarch = is_x64_pir_target() ? "x86_64-linux-gnu" : "aarch64-linux-gnu";

  char *cands[4];
  cands[0] = format("%s/usr/lib/%s", root, multiarch);
  cands[1] = format("%s/usr/local/lib", root);
  cands[2] = format("%s/usr/lib", root);
  cands[3] = format("%s/lib", root);
  for (int i = 0; i < 4; i++) {
    if (file_exists(cands[i]))
      strarray_push(paths, cands[i]);
  }
}

void run_assembler(const char *input, const char *output) {
  StringArray arr = {0};
  strarray_push(&arr, resolve_pirc());
  strarray_push(&arr, "--target");
  strarray_push(&arr, opt_pir_target);
  strarray_push(&arr, opt_pir_opt_level == 0 ? "-O0" : opt_pir_opt_level == 1 ? "-O1" : "-O2");
  strarray_push(&arr, "-c");
  strarray_push(&arr, input);
  strarray_push(&arr, "-o");
  strarray_push(&arr, output);
  strarray_push(&arr, NULL);
  run_subprocess(arr.data);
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
