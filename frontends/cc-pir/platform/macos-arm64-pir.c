/*
 * macOS ARM64 (aarch64-apple-darwin) platform driver for cc-pir.
 *
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Adapted from slimcc (Copyright (c) 2019 Rui Ueyama;
 * Copyright (c) 2023-2026 Hsiang-Ying Fu; MIT License).
 */
#include "pir-common.h"

static const char *resolve_sdkroot(void) {
  static const char *cached;
  if (cached)
    return cached;
  if (opt_isysroot && opt_isysroot[0]) {
    cached = opt_isysroot;
    return cached;
  }
  const char *env = getenv("SDKROOT");
  if (env && env[0] && file_exists(env)) {
    cached = env;
    return cached;
  }
  static const char *const candidates[] = {
    "/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk",
    "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk",
  };
  for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
    if (file_exists(candidates[i])) {
      cached = candidates[i];
      return cached;
    }
  }
  /* Fallback to xcrun --show-sdk-path */
  FILE *fp = popen("xcrun --show-sdk-path 2>/dev/null", "r");
  if (fp) {
    static char buf[1024];
    if (fgets(buf, sizeof(buf), fp)) {
      size_t n = strlen(buf);
      while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = '\0';
      if (n > 0 && file_exists(buf))
        cached = buf;
    }
    pclose(fp);
  }
  return cached;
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
  const char *os = pir_effective_os(pir_host_os_name());

  if (strcmp(os, "macos") == 0) {
    char *mac_fix = format("%s/platform_fix/macos_arm64", hdr_dir);
    if (file_exists(mac_fix))
      add_include_path(paths, mac_fix);
    add_include_path(paths, format("%s/include", hdr_dir));

    const char *sdk = resolve_sdkroot();
    if (sdk) {
      add_include_path(paths, format("%s/usr/include", sdk));
      static const char *const fw_subdirs[] = {
        "System/Library/Frameworks",
        "System/Library/SubFrameworks",
        "Library/Frameworks",
      };
      for (size_t i = 0; i < sizeof(fw_subdirs) / sizeof(fw_subdirs[0]); i++) {
        char *fw = format("%s/%s", sdk, fw_subdirs[i]);
        if (file_exists(fw))
          add_include_path(&sys_framework_paths, fw);
      }
    } else {
      add_include_path(paths, "/usr/include");
      if (file_exists("/System/Library/Frameworks"))
        add_include_path(&sys_framework_paths, "/System/Library/Frameworks");
      if (file_exists("/Library/Frameworks"))
        add_include_path(&sys_framework_paths, "/Library/Frameworks");
    }
    return;
  }

  /* Cross-targeting non-macOS OS: avoid host macOS SDK headers. */
  if (strcmp(os, "linux") == 0) {
    char *linux_fix = format("%s/platform_fix/linux", hdr_dir);
    if (file_exists(linux_fix))
      add_include_path(paths, linux_fix);
  }
  add_include_path(paths, format("%s/include", hdr_dir));
  if (opt_isysroot && opt_isysroot[0])
    add_include_path(paths, format("%s/usr/include", opt_isysroot));
}

void platform_search_dirs(StringArray *paths) {
  const char *os = pir_effective_os(pir_host_os_name());
  if (strcmp(os, "macos") == 0) {
    const char *sdk = resolve_sdkroot();
    if (sdk)
      strarray_push(paths, format("%s/usr/lib", sdk));
    strarray_push(paths, "/usr/lib");
    return;
  }
  /* Cross-targeting non-macOS OS: never query xcrun or leak host macOS SDK libs. */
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
  if (strcmp(pir_effective_os(pir_host_os_name()), "macos") == 0) {
    strarray_push(&arr, "-arch");
    strarray_push(&arr, is_x64_pir_target() ? "x86_64" : "arm64");
    if (opt_isysroot && opt_isysroot[0]) {
      strarray_push(&arr, "-isysroot");
      strarray_push(&arr, opt_isysroot);
    }
  } else if (opt_isysroot && opt_isysroot[0]) {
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
  if (strcmp(pir_effective_os(pir_host_os_name()), "macos") == 0) {
    strarray_push(&arr, "-arch");
    strarray_push(&arr, is_x64_pir_target() ? "x86_64" : "arm64");
    if (opt_isysroot && opt_isysroot[0]) {
      strarray_push(&arr, "-isysroot");
      strarray_push(&arr, opt_isysroot);
    }
  } else if (opt_isysroot && opt_isysroot[0]) {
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
