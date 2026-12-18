/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * p5-pir: Unified ISO/IEC 7185 Standard Pascal -> PIR v1.0.0 HIR compiler driver.
 * Runs the self-hosted Pascal-P5 frontend (`pcom`) and self-hosted P5 -> PIR
 * lowerer (`p5_to_pir`) to produce verified PIR v1.0.0 HIR.
 *
 * Strict C99 built on the PIR Platform Abstraction Layer (runtime/pir_os.h
 * and runtime/pir_rt_bufio.h), zero direct POSIX/OS headers or FILE* calls.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../runtime/pir_os.h"
#include "../../../runtime/pir_rt_bufio.h"

#define P5_PATH_MAX 4096

typedef struct {
    char triple[128];
    char arch[32];
    char os[32];
    char pal[32];
    char rt_pal[64];
    bool is_big_endian;
} P5TargetInfo;

typedef struct {
    bool existed;
    char *value;
} SavedEnv;

static char g_tmp_p5[P5_PATH_MAX];
static char g_tmp_lst[P5_PATH_MAX];
static char g_tmp_pir[P5_PATH_MAX];
static char g_tmp_cfg[P5_PATH_MAX];
static char g_tmp_err[P5_PATH_MAX];

static void stderr_write_all(const char *buf, size_t len) {
    if (len > 0) {
        (void)__pir_os_fd_write(PIR_FD_STDERR, buf, (int64_t)len);
    }
}

static void driver_err(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t len = ((size_t)n < sizeof(buf)) ? (size_t)n : (sizeof(buf) - 1);
        stderr_write_all(buf, len);
    }
}

static void unlink_if_set(char *path) {
    if (path[0]) {
        (void)__pir_os_path_unlink(path);
        path[0] = '\0';
    }
}

static void cleanup_temps(void) {
    unlink_if_set(g_tmp_p5);
    unlink_if_set(g_tmp_lst);
    unlink_if_set(g_tmp_pir);
    unlink_if_set(g_tmp_cfg);
    unlink_if_set(g_tmp_err);
}

static bool create_temp_file(char *out_path, size_t out_cap) {
    int32_t fd = __pir_os_temp_open(out_path, (int64_t)out_cap);
    if (fd < 0) {
        out_path[0] = '\0';
        return false;
    }
    (void)__pir_os_fd_close(fd);
    return true;
}

static bool is_path_sep(char c) {
    return c == '/' || c == '\\';
}

static const char *find_last_sep(const char *s) {
    const char *last = NULL;
    if (!s) return NULL;
    for (const char *p = s; *p; ++p) {
        if (is_path_sep(*p)) last = p;
    }
    return last;
}

static bool has_path_sep(const char *s) {
    return find_last_sep(s) != NULL;
}

static char *getenv_dup(const char *name) {
    int64_t n = __pir_os_getenv(name, NULL, 0);
    if (n < 0) return NULL;
    char *buf = (char *)__pir_os_alloc(n + 1);
    if (!buf) return NULL;
    if (__pir_os_getenv(name, buf, n + 1) < 0) {
        __pir_os_free(buf);
        return NULL;
    }
    return buf;
}

static SavedEnv save_env(const char *name) {
    SavedEnv s = { false, NULL };
    char *val = getenv_dup(name);
    if (val) {
        s.existed = true;
        s.value = val;
    }
    return s;
}

static void restore_env(const char *name, SavedEnv *s) {
    if (s->existed && s->value) {
        (void)__pir_os_setenv(name, s->value, 1);
    } else {
        (void)__pir_os_unsetenv(name);
    }
    __pir_os_free(s->value);
    s->value = NULL;
    s->existed = false;
}

static bool is_executable(const char *path) {
    if (!path || !path[0]) return false;
    int32_t kind = PIR_FILE_NONE;
    if (__pir_os_path_stat(path, 1, &kind, NULL, NULL, NULL) != PIR_OK) {
        return false;
    }
    if (kind != PIR_FILE_REG) return false;
    return __pir_os_path_access(path, PIR_ACCESS_X) == PIR_OK;
}

static bool ends_with_exe(const char *s) {
    size_t len = strlen(s);
    if (len < 4) return false;
    const char *t = s + len - 4;
    return t[0] == '.' &&
           (t[1] == 'e' || t[1] == 'E') &&
           (t[2] == 'x' || t[2] == 'X') &&
           (t[3] == 'e' || t[3] == 'E');
}

static bool try_tool_path(const char *cand, char *out, size_t out_sz) {
    if (!cand || !cand[0]) return false;
    if (is_executable(cand)) {
        int n = snprintf(out, out_sz, "%s", cand);
        return n >= 0 && (size_t)n < out_sz;
    }
    if (!ends_with_exe(cand)) {
        char with_exe[P5_PATH_MAX];
        int n = snprintf(with_exe, sizeof(with_exe), "%s.exe", cand);
        if (n >= 0 && (size_t)n < sizeof(with_exe) && is_executable(with_exe)) {
            int cn = snprintf(out, out_sz, "%s", with_exe);
            return cn >= 0 && (size_t)cn < out_sz;
        }
    }
    return false;
}

static char detect_path_list_sep(const char *path_env) {
    if (strchr(path_env, ';') != NULL) return ';';
    if (((path_env[0] >= 'A' && path_env[0] <= 'Z') ||
         (path_env[0] >= 'a' && path_env[0] <= 'z')) &&
        path_env[1] == ':') {
        return ';';
    }
    return ':';
}

static bool find_in_path(const char *name, char *out, size_t out_sz) {
    char *path_env = getenv_dup("PATH");
    if (!path_env || !path_env[0]) {
        __pir_os_free(path_env);
        return false;
    }
    char sep = detect_path_list_sep(path_env);
    const char *p = path_env;
    bool found = false;
    for (;;) {
        const char *delim = strchr(p, sep);
        size_t dlen = delim ? (size_t)(delim - p) : strlen(p);
        char cand[P5_PATH_MAX];
        int n;
        if (dlen == 0) {
            n = snprintf(cand, sizeof(cand), "./%s", name);
        } else {
            while (dlen > 1 && is_path_sep(p[dlen - 1])) --dlen;
            n = snprintf(cand, sizeof(cand), "%.*s/%s", (int)dlen, p, name);
        }
        if (n >= 0 && (size_t)n < sizeof(cand) && try_tool_path(cand, out, out_sz)) {
            found = true;
            break;
        }
        if (!delim) break;
        p = delim + 1;
    }
    __pir_os_free(path_env);
    return found;
}

static bool get_exe_dir(const char *argv0, char *out, size_t out_sz) {
    char raw[P5_PATH_MAX];
    raw[0] = '\0';
    int64_t en = __pir_os_exe_path(raw, (int64_t)sizeof(raw));
    if (en <= 0 || en >= (int64_t)sizeof(raw)) {
        raw[0] = '\0';
    }
    if (!raw[0] && argv0 && argv0[0]) {
        if (has_path_sep(argv0)) {
            int64_t rn = __pir_os_realpath(argv0, raw, (int64_t)sizeof(raw));
            if (rn <= 0 || rn >= (int64_t)sizeof(raw)) {
                int an = snprintf(raw, sizeof(raw), "%s", argv0);
                if (an < 0 || (size_t)an >= sizeof(raw)) raw[0] = '\0';
            }
        } else {
            char found[P5_PATH_MAX];
            if (find_in_path(argv0, found, sizeof(found))) {
                int64_t rn = __pir_os_realpath(found, raw, (int64_t)sizeof(raw));
                if (rn <= 0 || rn >= (int64_t)sizeof(raw)) {
                    int fn = snprintf(raw, sizeof(raw), "%s", found);
                    if (fn < 0 || (size_t)fn >= sizeof(raw)) raw[0] = '\0';
                }
            }
        }
    }
    char resolved[P5_PATH_MAX];
    const char *src = raw;
    if (raw[0]) {
        int64_t rn = __pir_os_realpath(raw, resolved, (int64_t)sizeof(resolved));
        if (rn > 0 && rn < (int64_t)sizeof(resolved)) {
            src = resolved;
        }
    }
    const char *slash = find_last_sep(src);
    if (!slash) {
        int dn = snprintf(out, out_sz, ".");
        return dn >= 0 && (size_t)dn < out_sz;
    }
    size_t dlen = (size_t)(slash - src);
    if (dlen == 0) {
        int rn = snprintf(out, out_sz, "%c", *slash);
        return rn >= 0 && (size_t)rn < out_sz;
    }
    if (dlen == 2 && src[1] == ':') {
        dlen = 3;
    }
    if (dlen >= out_sz) return false;
    memcpy(out, src, dlen);
    out[dlen] = '\0';
    return true;
}

static bool find_tool(const char *argv0, const char *override, const char *env_var,
                      const char *tool_name, char *out, size_t out_sz) {
    if (override && override[0]) {
        return try_tool_path(override, out, out_sz);
    }
    char *env_val = getenv_dup(env_var);
    if (env_val && env_val[0]) {
        bool ok = try_tool_path(env_val, out, out_sz);
        __pir_os_free(env_val);
        if (ok) return true;
    } else {
        __pir_os_free(env_val);
    }
    char dir[P5_PATH_MAX];
    if (get_exe_dir(argv0, dir, sizeof(dir))) {
        char cand[P5_PATH_MAX];
        int n;
        /* 1. Sibling bin/<tool> (repo build layout) */
        n = snprintf(cand, sizeof(cand), "%s/%s", dir, tool_name);
        if (n >= 0 && (size_t)n < sizeof(cand) && try_tool_path(cand, out, out_sz)) return true;
        /* 2. Release tarball layout: <prefix>/bin/p5-pir -> <prefix>/lib/p5-pir/bin/<tool> */
        n = snprintf(cand, sizeof(cand), "%s/../lib/p5-pir/bin/%s", dir, tool_name);
        if (n >= 0 && (size_t)n < sizeof(cand) && try_tool_path(cand, out, out_sz)) return true;
        /* 3. Stage 2 build dir fallback */
        n = snprintf(cand, sizeof(cand), "%s/../build/stage2/%s", dir, tool_name);
        if (n >= 0 && (size_t)n < sizeof(cand) && try_tool_path(cand, out, out_sz)) return true;
    }
    return false;
}

static bool resolve_pirc(const char *argv0, const char *pirc_override,
                         char *out, size_t out_sz, bool *out_search_path) {
    *out_search_path = false;
    if (pirc_override && pirc_override[0]) {
        if (try_tool_path(pirc_override, out, out_sz)) return true;
        int n = snprintf(out, out_sz, "%s", pirc_override);
        if (n < 0 || (size_t)n >= out_sz) return false;
        *out_search_path = !has_path_sep(out);
        return true;
    }
    char *env_val = getenv_dup("PIRC");
    if (env_val && env_val[0]) {
        if (try_tool_path(env_val, out, out_sz)) {
            __pir_os_free(env_val);
            return true;
        }
        int n = snprintf(out, out_sz, "%s", env_val);
        __pir_os_free(env_val);
        if (n < 0 || (size_t)n >= out_sz) return false;
        *out_search_path = !has_path_sep(out);
        return true;
    }
    __pir_os_free(env_val);

    char dir[P5_PATH_MAX];
    if (get_exe_dir(argv0, dir, sizeof(dir))) {
        char cand[P5_PATH_MAX];
        int n;
        /* 1. Release tarball layout: <prefix>/bin/p5-pir -> <prefix>/bin/pirc */
        n = snprintf(cand, sizeof(cand), "%s/pirc", dir);
        if (n >= 0 && (size_t)n < sizeof(cand) && try_tool_path(cand, out, out_sz)) return true;
        /* 2. Repo layout: frontends/p5-pir/bin/p5-pir -> build/pirc or build/pirc-san */
        n = snprintf(cand, sizeof(cand), "%s/../../../build/pirc", dir);
        if (n >= 0 && (size_t)n < sizeof(cand) && try_tool_path(cand, out, out_sz)) return true;
        n = snprintf(cand, sizeof(cand), "%s/../../../build/pirc-san", dir);
        if (n >= 0 && (size_t)n < sizeof(cand) && try_tool_path(cand, out, out_sz)) return true;
    }
    int n = snprintf(out, out_sz, "pirc");
    if (n < 0 || (size_t)n >= out_sz) return false;
    *out_search_path = true;
    return true;
}

static bool query_target_info(const char *pirc_path, bool search_path,
                              const char *req_triple, P5TargetInfo *out) {
    memset(out, 0, sizeof(*out));
    char tgt_flag[280];
    const char *argv[4];
    int ac = 0;
    argv[ac++] = pirc_path;
    if (req_triple && req_triple[0]) {
        int n = snprintf(tgt_flag, sizeof(tgt_flag), "--target=%s", req_triple);
        if (n < 0 || (size_t)n >= sizeof(tgt_flag)) return false;
        argv[ac++] = tgt_flag;
    }
    argv[ac++] = "--print-target-info";
    argv[ac] = NULL;

    int32_t flags = PIR_PROC_CAPTURE_OUT | (search_path ? PIR_PROC_SEARCH_PATH : 0);
    void *proc = __pir_os_proc_spawn(pirc_path, argv, flags);
    if (!proc) return false;

    char buf[4096];
    size_t total = 0;
    for (;;) {
        if (total + 1 < sizeof(buf)) {
            int64_t r = __pir_os_proc_read(proc, buf + total,
                                           (int64_t)(sizeof(buf) - 1 - total));
            if (r <= 0) break;
            total += (size_t)r;
        } else {
            char drain[256];
            int64_t r = __pir_os_proc_read(proc, drain, (int64_t)sizeof(drain));
            if (r <= 0) break;
        }
    }
    buf[total] = '\0';

    int32_t rc = __pir_os_proc_wait(proc);
    __pir_os_proc_free(proc);
    if (rc != 0) return false;

    bool saw_endian = false;
    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        size_t llen = strlen(p);
        if (llen > 0 && p[llen - 1] == '\r') p[llen - 1] = '\0';
        char *eq = strchr(p, '=');
        if (eq) {
            *eq = '\0';
            const char *k = p;
            const char *v = eq + 1;
            if (strcmp(k, "triple") == 0) {
                (void)snprintf(out->triple, sizeof(out->triple), "%s", v);
            } else if (strcmp(k, "arch") == 0) {
                (void)snprintf(out->arch, sizeof(out->arch), "%s", v);
            } else if (strcmp(k, "os") == 0) {
                (void)snprintf(out->os, sizeof(out->os), "%s", v);
            } else if (strcmp(k, "pal") == 0) {
                (void)snprintf(out->pal, sizeof(out->pal), "%s", v);
            } else if (strcmp(k, "rt_pal") == 0) {
                (void)snprintf(out->rt_pal, sizeof(out->rt_pal), "%s", v);
            } else if (strcmp(k, "endian") == 0) {
                out->is_big_endian = (strcmp(v, "big") == 0);
                saw_endian = true;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return saw_endian && out->triple[0] != '\0' && out->arch[0] != '\0' && out->os[0] != '\0';
}

static int run_pcom(const char *pcom_path, const char *pas_path,
                    const char *p5_path, const char *lst_path) {
    int32_t lfd = __pir_os_fd_open(lst_path, PIR_O_WRONLY | PIR_O_CREAT | PIR_O_TRUNC, 0600);
    if (lfd < 0) {
        driver_err("p5-pir: cannot open listing temp file '%s' (err=%d)\n", lst_path, (int)lfd);
        return -1;
    }

    SavedEnv old_prd = save_env("P5_PRD");
    SavedEnv old_prr = save_env("P5_PRR");
    int32_t rc = -1;
    if (__pir_os_setenv("P5_PRD", pas_path, 1) != PIR_OK ||
        __pir_os_setenv("P5_PRR", p5_path, 1) != PIR_OK) {
        driver_err("p5-pir: failed to set P5_PRD/P5_PRR\n");
    } else {
        const char *argv[2] = { pcom_path, NULL };
        rc = __pir_os_spawn_redir(pcom_path, argv, -1, lfd, -1);
    }

    restore_env("P5_PRD", &old_prd);
    restore_env("P5_PRR", &old_prr);
    (void)__pir_os_fd_close(lfd);

    if (rc < 0) {
        driver_err("p5-pir: failed to run pcom '%s' (err=%d)\n", pcom_path, (int)rc);
        return -1;
    }
    if (rc >= 128) {
        driver_err("p5-pir: pcom terminated by signal %d\n", (int)(rc - 128));
        return -1;
    }
    return (int)rc;
}

static int run_p5_to_pir(const char *lower_path, const char *p5_path,
                         const char *pir_path, const char *target,
                         bool checks, bool target_be) {
    int32_t cfg_fd = __pir_os_temp_open(g_tmp_cfg, (int64_t)sizeof(g_tmp_cfg));
    if (cfg_fd < 0) {
        g_tmp_cfg[0] = '\0';
        driver_err("p5-pir: failed to create config temp file (err=%d)\n", (int)cfg_fd);
        return 1;
    }
    int32_t out_fd = __pir_os_temp_open(g_tmp_err, (int64_t)sizeof(g_tmp_err));
    if (out_fd < 0) {
        g_tmp_err[0] = '\0';
        (void)__pir_os_fd_close(cfg_fd);
        unlink_if_set(g_tmp_cfg);
        driver_err("p5-pir: failed to create output temp file (err=%d)\n", (int)out_fd);
        return 1;
    }

    char cfg_buf[512];
    int cfg_n = snprintf(cfg_buf, sizeof(cfg_buf), "%d\n%s\n%d\n",
                         checks ? 1 : 0, target ? target : "", target_be ? 1 : 0);
    if (cfg_n <= 0 || (size_t)cfg_n >= sizeof(cfg_buf) ||
        __pir_os_fd_write(cfg_fd, cfg_buf, (int64_t)cfg_n) != (int64_t)cfg_n ||
        __pir_os_fd_seek(cfg_fd, 0, PIR_SEEK_SET) < 0) {
        (void)__pir_os_fd_close(cfg_fd);
        (void)__pir_os_fd_close(out_fd);
        unlink_if_set(g_tmp_cfg);
        unlink_if_set(g_tmp_err);
        driver_err("p5-pir: failed to write lowerer config\n");
        return 1;
    }

    SavedEnv old_prd = save_env("P5_PRD");
    SavedEnv old_prr = save_env("P5_PRR");
    int32_t rc = -1;
    if (__pir_os_setenv("P5_PRD", p5_path, 1) != PIR_OK ||
        __pir_os_setenv("P5_PRR", pir_path, 1) != PIR_OK) {
        driver_err("p5-pir: failed to set P5_PRD/P5_PRR\n");
    } else {
        const char *argv[2] = { lower_path, NULL };
        rc = __pir_os_spawn_redir(lower_path, argv, cfg_fd, out_fd, -1);
    }

    restore_env("P5_PRD", &old_prd);
    restore_env("P5_PRR", &old_prr);
    (void)__pir_os_fd_close(cfg_fd);
    unlink_if_set(g_tmp_cfg);

    bool saw_err_out = false;
    if (__pir_os_fd_seek(out_fd, 0, PIR_SEEK_SET) >= 0) {
        char rbuf[1024];
        for (;;) {
            int64_t nr = __pir_os_fd_read(out_fd, rbuf, (int64_t)sizeof(rbuf));
            if (nr <= 0) break;
            saw_err_out = true;
            stderr_write_all(rbuf, (size_t)nr);
        }
    }
    (void)__pir_os_fd_close(out_fd);
    unlink_if_set(g_tmp_err);

    if (rc < 0) {
        driver_err("p5-pir: failed to run p5_to_pir '%s' (err=%d)\n", lower_path, (int)rc);
        return 1;
    }
    if (rc >= 128) {
        driver_err("p5-pir: p5_to_pir terminated by signal %d\n", (int)(rc - 128));
        return 1;
    }
    if (rc != 0 || saw_err_out) {
        return 1;
    }
    return 0;
}

static size_t bf_read_line(PirBufFile *bf, char *buf, size_t cap) {
    if (cap <= 1) return 0;
    size_t n = 0;
    while (n + 1 < cap) {
        int32_t c = pir_bf_getc(bf);
        if (c < 0) break;
        buf[n++] = (char)(uint8_t)c;
        if (c == '\n') break;
    }
    buf[n] = '\0';
    return n;
}

static bool pcom_had_errors(const char *lst_path, bool dump_always) {
    PirBufFile bf;
    if (pir_bf_open(&bf, lst_path, PIR_O_RDONLY, 0) != PIR_OK) return true;
    bool had_err = false;
    bool saw_summary = false;
    bool last_summary_valid = false;
    long last_summary_errs = 0;
    bool at_line_start = true;
    char buf[1024];
    for (;;) {
        size_t len = bf_read_line(&bf, buf, sizeof(buf));
        if (len == 0) break;
        if (at_line_start) {
            if (strncmp(buf, "Errors in program:", 18) == 0) {
                char *endp = NULL;
                long n = strtol(buf + 18, &endp, 10);
                saw_summary = true;
                last_summary_valid = (endp != buf + 18);
                last_summary_errs = n;
            } else if (strncmp(buf, "*** Error:", 10) == 0 ||
                       strncmp(buf, "**** Error:", 11) == 0) {
                had_err = true;
            }
        }
        at_line_start = (buf[len - 1] == '\n');
    }
    if (!saw_summary || !last_summary_valid || last_summary_errs != 0) {
        had_err = true;
    }
    if (had_err || dump_always) {
        if (pir_bf_seek(&bf, 0, PIR_SEEK_SET) >= 0) {
            for (;;) {
                int64_t nr = pir_bf_read(&bf, buf, (int64_t)sizeof(buf));
                if (nr <= 0) break;
                stderr_write_all(buf, (size_t)nr);
            }
        }
    }
    (void)pir_bf_close(&bf);
    return had_err;
}

static int copy_file(const char *src_path, const char *dst_path) {
    PirBufFile src;
    int32_t src_rc = pir_bf_open(&src, src_path, PIR_O_RDONLY, 0);
    if (src_rc != PIR_OK) {
        driver_err("p5-pir: cannot open '%s' (err=%d)\n", src_path, (int)src_rc);
        return 1;
    }
    PirBufFile dst;
    if (dst_path) {
        int32_t dst_rc = pir_bf_open(&dst, dst_path,
                                     PIR_O_WRONLY | PIR_O_CREAT | PIR_O_TRUNC, 0666);
        if (dst_rc != PIR_OK) {
            driver_err("p5-pir: cannot open '%s' (err=%d)\n", dst_path, (int)dst_rc);
            (void)pir_bf_close(&src);
            return 1;
        }
    } else {
        pir_bf_init_fd(&dst, PIR_FD_STDOUT, 0);
    }

    char buf[8192];
    int rc = 0;
    for (;;) {
        int64_t nr = pir_bf_read(&src, buf, (int64_t)sizeof(buf));
        if (nr < 0) {
            driver_err("p5-pir: read failed on '%s' (err=%d)\n", src_path, (int)nr);
            rc = 1;
            break;
        }
        if (nr == 0) break;
        if (pir_bf_write(&dst, buf, nr) != nr) {
            driver_err("p5-pir: write failed on '%s'\n", dst_path ? dst_path : "stdout");
            rc = 1;
            break;
        }
    }
    (void)pir_bf_close(&src);
    if (dst_path) {
        if (pir_bf_close(&dst) != PIR_OK) {
            driver_err("p5-pir: close failed on '%s'\n", dst_path);
            rc = 1;
        }
    } else {
        if (pir_bf_flush(&dst) != PIR_OK) {
            driver_err("p5-pir: flush failed on stdout\n");
            rc = 1;
        }
    }
    return rc;
}

static void print_usage(void) {
    driver_err(
        "Usage: p5-pir [options] <input.pas>\n"
        "ISO/IEC 7185 Standard Pascal (Pascal-P5) -> PIR v1.0.0 HIR compiler\n\n"
        "Options:\n"
        "  -o <file>             Write PIR v1.0.0 HIR output to <file> (default: stdout)\n"
        "  --target=<triple>     Emit .target \"<triple>\" directive in PIR output\n"
        "  --no-checks           Omit ISO 7185 runtime range/nil/variant/div-zero checks\n"
        "  --emit-pcode <file>   Also write intermediate P5 P-code to <file>\n"
        "  --pcode-only          Stop after pcom and write P5 P-code to -o (or stdout)\n"
        "  --pcom=<path>         Override path to pcom frontend binary\n"
        "  --p5-to-pir=<path>    Override path to p5_to_pir lowerer binary\n"
        "  --pirc=<path>         Override path to pirc compiler binary (for target info)\n"
        "  --list                Print Pascal-P5 compiler listing to stderr\n"
        "  -h, --help            Show this help message\n");
}

int main(int argc, char **argv) {
    const char *in_path = NULL;
    const char *out_path = NULL;
    const char *target = NULL;
    const char *emit_pcode = NULL;
    const char *pcom_override = NULL;
    const char *lower_override = NULL;
    const char *pirc_override = NULL;
    bool checks = true;
    bool pcode_only = false;
    bool show_list = false;

    bool end_opts = false;
    for (int i = 1; i < argc; i++) {
        if (!end_opts && strcmp(argv[i], "--") == 0) {
            end_opts = true;
            continue;
        }
        if (!end_opts && strcmp(argv[i], "-o") == 0) {
            if (i + 1 >= argc) {
                driver_err("p5-pir: option '-o' requires an argument\n");
                return 1;
            }
            out_path = argv[++i];
        } else if (!end_opts && strncmp(argv[i], "--target=", 9) == 0) {
            target = argv[i] + 9;
        } else if (!end_opts && strcmp(argv[i], "--no-checks") == 0) {
            checks = false;
        } else if (!end_opts && strcmp(argv[i], "--emit-pcode") == 0) {
            if (i + 1 >= argc) {
                driver_err("p5-pir: option '--emit-pcode' requires an argument\n");
                return 1;
            }
            emit_pcode = argv[++i];
        } else if (!end_opts && strcmp(argv[i], "--pcode-only") == 0) {
            pcode_only = true;
        } else if (!end_opts && strncmp(argv[i], "--pcom=", 7) == 0) {
            if (argv[i][7] == '\0') {
                driver_err("p5-pir: option '--pcom=' requires a non-empty path\n");
                return 1;
            }
            pcom_override = argv[i] + 7;
        } else if (!end_opts && strncmp(argv[i], "--p5-to-pir=", 12) == 0) {
            if (argv[i][12] == '\0') {
                driver_err("p5-pir: option '--p5-to-pir=' requires a non-empty path\n");
                return 1;
            }
            lower_override = argv[i] + 12;
        } else if (!end_opts && strncmp(argv[i], "--pirc=", 7) == 0) {
            if (argv[i][7] == '\0') {
                driver_err("p5-pir: option '--pirc=' requires a non-empty path\n");
                return 1;
            }
            pirc_override = argv[i] + 7;
        } else if (!end_opts && strcmp(argv[i], "--list") == 0) {
            show_list = true;
        } else if (!end_opts && (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)) {
            print_usage();
            return 0;
        } else if (!end_opts && argv[i][0] == '-') {
            driver_err("p5-pir: unknown option '%s'\n", argv[i]);
            return 1;
        } else {
            if (in_path != NULL) {
                driver_err("p5-pir: multiple input files specified ('%s' and '%s')\n",
                           in_path, argv[i]);
                return 1;
            }
            in_path = argv[i];
        }
    }

    if (!in_path) {
        print_usage();
        return 1;
    }

    char pcom_path[P5_PATH_MAX];
    if (!find_tool(argv[0], pcom_override, "P5_PCOM", "pcom", pcom_path, sizeof(pcom_path))) {
        driver_err("p5-pir: cannot locate pcom binary (use --pcom=<path> or P5_PCOM)\n");
        return 1;
    }

    char lower_path[P5_PATH_MAX];
    lower_path[0] = '\0';
    P5TargetInfo tinfo;
    memset(&tinfo, 0, sizeof(tinfo));
    if (!pcode_only) {
        if (!find_tool(argv[0], lower_override, "P5_TO_PIR", "p5_to_pir",
                       lower_path, sizeof(lower_path))) {
            driver_err("p5-pir: cannot locate p5_to_pir binary (use --p5-to-pir=<path> or P5_TO_PIR)\n");
            return 1;
        }
        char pirc_path[P5_PATH_MAX];
        bool pirc_search_path = false;
        if (!resolve_pirc(argv[0], pirc_override, pirc_path, sizeof(pirc_path), &pirc_search_path) ||
            !query_target_info(pirc_path, pirc_search_path, target, &tinfo)) {
            driver_err("p5-pir: failed to query target info via '%s --print-target-info' "
                       "(use --pirc=<path> or PIRC)\n", pirc_path);
            return 1;
        }
    }

    (void)__pir_os_atexit(cleanup_temps);

    if (!create_temp_file(g_tmp_p5, sizeof(g_tmp_p5))) {
        driver_err("p5-pir: failed to create temporary P-code file\n");
        return 1;
    }

    if (!create_temp_file(g_tmp_lst, sizeof(g_tmp_lst))) {
        cleanup_temps();
        driver_err("p5-pir: failed to create temporary listing file\n");
        return 1;
    }

    int rc = run_pcom(pcom_path, in_path, g_tmp_p5, g_tmp_lst);
    bool list_err = pcom_had_errors(g_tmp_lst, show_list || rc != 0);
    if (rc != 0 || list_err) {
        cleanup_temps();
        return 1;
    }

    if (emit_pcode) {
        if (copy_file(g_tmp_p5, emit_pcode) != 0) {
            cleanup_temps();
            return 1;
        }
    }

    int res = 0;
    if (pcode_only) {
        res = copy_file(g_tmp_p5, out_path);
    } else if (out_path) {
        res = run_p5_to_pir(lower_path, g_tmp_p5, out_path, target, checks, tinfo.is_big_endian);
    } else {
        if (!create_temp_file(g_tmp_pir, sizeof(g_tmp_pir))) {
            cleanup_temps();
            driver_err("p5-pir: failed to create temporary PIR output file\n");
            return 1;
        }
        res = run_p5_to_pir(lower_path, g_tmp_p5, g_tmp_pir, target, checks, tinfo.is_big_endian);
        if (res == 0) {
            res = copy_file(g_tmp_pir, NULL);
        }
    }

    cleanup_temps();
    return res;
}
