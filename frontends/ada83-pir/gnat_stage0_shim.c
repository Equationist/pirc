/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Stage-0 GNAT bootstrap bridge ONLY (linked by ada83_pir.gpr when building
 * Stage 0 with GNAT -gnat83). Self-hosted Stage 1/2 builds link against our
 * own Ada 83 runtime (ada_rt_pir.o + pir_os.o) and never use this file.
 */
#include <stdint.h>
#include <string.h>

extern int gnat_argc;
extern char **gnat_argv;
extern int gnat_exit_status;

int32_t __ada_cmd_arg_count(void) {
    return (gnat_argc > 1) ? (int32_t)(gnat_argc - 1) : 0;
}

int32_t __ada_cmd_arg_len(int32_t idx) {
    if (idx < 0 || idx >= gnat_argc || !gnat_argv || !gnat_argv[idx]) return 0;
    return (int32_t)strlen(gnat_argv[idx]);
}

int32_t __ada_cmd_arg_copy(int32_t idx, char *buf, int32_t max_len) {
    if (idx < 0 || idx >= gnat_argc || !gnat_argv || !gnat_argv[idx] || !buf || max_len <= 0) return 0;
    size_t len = strlen(gnat_argv[idx]);
    if (len > (size_t)max_len) len = (size_t)max_len;
    if (len > 0) memcpy(buf, gnat_argv[idx], len);
    return (int32_t)len;
}

void __ada_cmd_set_exit_status(int32_t code) {
    gnat_exit_status = (int)code;
}
