/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Shared C99/C11 utilities for upstream PIR frontend bridges (c3-pir, hare-pir).
 * Provides growable PIR text buffer, PIR identifier/symbol/bytes quoting,
 * pirc --print-target-info probing, EINTR-safe subprocess execution, temp dir
 * creation, pirc/cc path resolution, macOS -arch flags, and atomic runtime
 * object caching.
 *
 * All functions are `static inline` (or compiled when PIR_BRIDGE_COMMON_IMPL
 * is defined in a single translation unit if preferred; here everything is
 * small and `static` so any TU can include cleanly with zero linker conflicts).
 */

#ifndef PIR_BRIDGE_COMMON_H
#define PIR_BRIDGE_COMMON_H

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
char *mkdtemp(char *);
#endif
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* =========================================================================
 * Growable text buffer
 * ========================================================================= */

typedef struct PirCommonBuf {
    char *data;
    size_t len;
    size_t cap;
} PirCommonBuf;

static inline void pir_cbuf_init(PirCommonBuf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static inline void pir_cbuf_free(PirCommonBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static inline void pir_cbuf_reserve(PirCommonBuf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    size_t ncap = b->cap ? b->cap * 2 : 4096;
    while (ncap < b->len + extra + 1) {
        if (ncap > (SIZE_MAX / 2)) {
            fprintf(stderr, "pir-bridge: buffer overflow\n");
            abort();
        }
        ncap *= 2;
    }
    char *nd = (char *)realloc(b->data, ncap);
    if (!nd) {
        fprintf(stderr, "pir-bridge: out of memory\n");
        abort();
    }
    b->data = nd;
    b->cap = ncap;
}

static inline void pir_cbuf_putc(PirCommonBuf *b, char c) {
    pir_cbuf_reserve(b, 1);
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

static inline void pir_cbuf_putn(PirCommonBuf *b, const char *s, size_t n) {
    if (n == 0) return;
    pir_cbuf_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static inline void pir_cbuf_puts(PirCommonBuf *b, const char *s) {
    if (!s) return;
    pir_cbuf_putn(b, s, strlen(s));
}

static inline void pir_cbuf_vprintf(PirCommonBuf *b, const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int needed = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (needed <= 0) return;
    pir_cbuf_reserve(b, (size_t)needed);
    vsnprintf(b->data + b->len, (size_t)needed + 1, fmt, ap);
    b->len += (size_t)needed;
}

static inline void pir_cbuf_printf(PirCommonBuf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pir_cbuf_vprintf(b, fmt, ap);
    va_end(ap);
}

/* =========================================================================
 * PIR identifier / symbol / string quoting (docs/PIR.md §2.3)
 * ========================================================================= */

static inline bool pir_common_is_bare_ident(const char *s) {
    if (!s || !s[0]) return false;
    unsigned char c0 = (unsigned char)s[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_')) {
        return false;
    }
    for (const char *p = s + 1; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

static inline void pir_cbuf_emit_quoted_bytes(PirCommonBuf *b, const char *bytes, size_t len) {
    pir_cbuf_putc(b, '"');
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)bytes[i];
        switch (c) {
        case '\\': pir_cbuf_puts(b, "\\\\"); break;
        case '"':  pir_cbuf_puts(b, "\\\""); break;
        case '\n': pir_cbuf_puts(b, "\\n"); break;
        case '\r': pir_cbuf_puts(b, "\\r"); break;
        case '\t': pir_cbuf_puts(b, "\\t"); break;
        default:
            if (c >= 0x20 && c < 0x7f) {
                pir_cbuf_putc(b, (char)c);
            } else {
                pir_cbuf_printf(b, "\\x%02x", (unsigned)c);
            }
            break;
        }
    }
    pir_cbuf_putc(b, '"');
}

static inline void pir_cbuf_emit_quoted_str(PirCommonBuf *b, const char *s) {
    if (!s) s = "";
    pir_cbuf_emit_quoted_bytes(b, s, strlen(s));
}

/* Always emits a valid non-empty PIR @symbol (docs/PIR.md forbids @""). */
static inline void pir_cbuf_emit_sym(PirCommonBuf *b, const char *name) {
    if (!name || !name[0]) name = "_anon";
    pir_cbuf_putc(b, '@');
    if (pir_common_is_bare_ident(name)) {
        pir_cbuf_puts(b, name);
    } else {
        pir_cbuf_emit_quoted_bytes(b, name, strlen(name));
    }
}

/* =========================================================================
 * Target probing & POSIX driver helpers
 * ========================================================================= */

typedef struct PirCommonTargetInfo {
    char triple[128];
    char arch[32];
    char os[32];
    char abi[32];
    char obj_format[32];
    char pal[32];
    char rt_pal[64];
    char rt_arch[64];
    int  ptr_bytes;
    int  ptr_align;
    int  c_int_bytes;
    bool is_big_endian;
} PirCommonTargetInfo;

#if defined(__unix__) || defined(__APPLE__)

static inline bool pir_common_file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static inline void pir_common_mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len == 0) return;
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

static inline const char *pir_common_resolve_cc(void) {
    const char *cc = getenv("CC");
    return (cc && cc[0]) ? cc : "cc";
}

static inline void pir_common_resolve_pirc(const char *explicit_pirc,
                                           const char *repo_root,
                                           char *out, size_t out_sz) {
    if (explicit_pirc && explicit_pirc[0]) {
        snprintf(out, out_sz, "%s", explicit_pirc);
        return;
    }
    const char *env = getenv("PIRC");
    if (env && env[0]) {
        snprintf(out, out_sz, "%s", env);
        return;
    }
    if (repo_root && repo_root[0]) {
        snprintf(out, out_sz, "%s/build/pirc", repo_root);
        if (pir_common_file_exists(out)) return;
        snprintf(out, out_sz, "%s/build/pirc-san", repo_root);
        if (pir_common_file_exists(out)) return;
    }
    snprintf(out, out_sz, "pirc");
}

static inline int pir_common_run_cmd(const char *tool_name, char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "%s: failed to exec '%s': %s\n",
                tool_name ? tool_name : "pir-bridge", argv[0], strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        perror("waitpid");
        return 1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

static inline bool pir_common_make_temp_dir(const char *prefix,
                                            char *out, size_t out_sz) {
    const char *tmp_base = getenv("TMPDIR");
    if (!tmp_base || !tmp_base[0]) tmp_base = "/tmp";
    size_t tlen = strlen(tmp_base);
    while (tlen > 1 && tmp_base[tlen - 1] == '/') --tlen;
    snprintf(out, out_sz, "%.*s/%s_XXXXXX", (int)tlen, tmp_base, prefix);
    return mkdtemp(out) != NULL;
}

static inline void pir_common_append_macos_arch_flags(const char *os,
                                                      const char *arch,
                                                      char **argv, int *ac) {
    if (!os || strcmp(os, "macos") != 0 || !arch) return;
    if (strcmp(arch, "x86_64") == 0) {
        argv[(*ac)++] = (char *)"-arch";
        argv[(*ac)++] = (char *)"x86_64";
    } else if (strcmp(arch, "aarch64") == 0) {
        argv[(*ac)++] = (char *)"-arch";
        argv[(*ac)++] = (char *)"arm64";
    }
}

static inline bool pir_common_query_target_info(const char *pirc_path,
                                                const char *req_triple,
                                                PirCommonTargetInfo *out) {
    memset(out, 0, sizeof(*out));
    out->ptr_bytes   = 8;
    out->ptr_align   = 8;
    out->c_int_bytes = 4;

    int pipefd[2];
    if (pipe(pipefd) != 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        char tgt_flag[256];
        char *argv[4];
        int ac = 0;
        argv[ac++] = (char *)pirc_path;
        if (req_triple && req_triple[0]) {
            snprintf(tgt_flag, sizeof(tgt_flag), "--target=%s", req_triple);
            argv[ac++] = tgt_flag;
        }
        argv[ac++] = (char *)"--print-target-info";
        argv[ac] = NULL;
        execvp(pirc_path, argv);
        _exit(127);
    }

    close(pipefd[1]);
    char buf[4096];
    size_t total = 0;
    for (;;) {
        if (total + 1 >= sizeof(buf)) break;
        ssize_t n = read(pipefd[0], buf + total, sizeof(buf) - 1 - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    close(pipefd[0]);
    buf[total] = '\0';

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return false;
    }

    bool saw_ptr_align = false;
    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        size_t line_len = strlen(p);
        if (line_len > 0 && p[line_len - 1] == '\r') p[line_len - 1] = '\0';
        char *eq = strchr(p, '=');
        if (eq) {
            *eq = '\0';
            const char *k = p;
            const char *v = eq + 1;
            if (strcmp(k, "triple") == 0) snprintf(out->triple, sizeof(out->triple), "%s", v);
            else if (strcmp(k, "arch") == 0) snprintf(out->arch, sizeof(out->arch), "%s", v);
            else if (strcmp(k, "os") == 0) snprintf(out->os, sizeof(out->os), "%s", v);
            else if (strcmp(k, "abi") == 0) snprintf(out->abi, sizeof(out->abi), "%s", v);
            else if (strcmp(k, "obj_format") == 0) snprintf(out->obj_format, sizeof(out->obj_format), "%s", v);
            else if (strcmp(k, "pal") == 0) snprintf(out->pal, sizeof(out->pal), "%s", v);
            else if (strcmp(k, "rt_pal") == 0) snprintf(out->rt_pal, sizeof(out->rt_pal), "%s", v);
            else if (strcmp(k, "rt_arch") == 0) snprintf(out->rt_arch, sizeof(out->rt_arch), "%s", v);
            else if (strcmp(k, "ptr_bytes") == 0) out->ptr_bytes = atoi(v);
            else if (strcmp(k, "ptr_align") == 0) { out->ptr_align = atoi(v); saw_ptr_align = true; }
            else if (strcmp(k, "c_int_bytes") == 0) out->c_int_bytes = atoi(v);
            else if (strcmp(k, "endian") == 0) out->is_big_endian = (strcmp(v, "big") == 0);
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (!saw_ptr_align) out->ptr_align = out->ptr_bytes;
    return out->triple[0] != '\0' && out->arch[0] != '\0' && out->os[0] != '\0';
}

/* Compile a C runtime file into a target-keyed cached object atomically
 * (writes to <out>.tmp.<pid> then rename() to avoid parallel cache races). */
static inline bool pir_common_compile_rt_obj_atomic(const char *tool_name,
                                                    const char *cache_dir,
                                                    const char *rt_src,
                                                    const char *rt_stem,
                                                    const char *triple,
                                                    const char *os,
                                                    const char *arch,
                                                    char *out_obj, size_t out_sz) {
    pir_common_mkdir_p(cache_dir);

    char safe_triple[128];
    size_t ti = 0;
    for (const char *p = triple; p && *p && ti + 1 < sizeof(safe_triple); ++p) {
        char c = *p;
        safe_triple[ti++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                             (c >= '0' && c <= '9') || c == '_') ? c : '_';
    }
    safe_triple[ti] = '\0';
    snprintf(out_obj, out_sz, "%s/%s_%s.o", cache_dir, rt_stem, safe_triple);

    struct stat src_st, obj_st;
    if (stat(rt_src, &src_st) != 0) {
        fprintf(stderr, "%s: runtime source not found at '%s'\n",
                tool_name ? tool_name : "pir-bridge", rt_src);
        return false;
    }
    if (stat(out_obj, &obj_st) == 0 && obj_st.st_mtime >= src_st.st_mtime) {
        return true;
    }

    char tmp_obj[PATH_MAX];
    snprintf(tmp_obj, sizeof(tmp_obj), "%s.tmp.%ld", out_obj, (long)getpid());

    const char *cc = pir_common_resolve_cc();
    char *argv[16];
    int ac = 0;
    argv[ac++] = (char *)cc;
    argv[ac++] = (char *)"-std=c99";
    argv[ac++] = (char *)"-O2";
    argv[ac++] = (char *)"-c";
    pir_common_append_macos_arch_flags(os, arch, argv, &ac);
    argv[ac++] = (char *)rt_src;
    argv[ac++] = (char *)"-o";
    argv[ac++] = tmp_obj;
    argv[ac] = NULL;

    if (pir_common_run_cmd(tool_name, argv) != 0) {
        (void)unlink(tmp_obj);
        return false;
    }
    if (rename(tmp_obj, out_obj) != 0) {
        (void)unlink(tmp_obj);
        return false;
    }
    return true;
}

static inline void pir_common_append_pal_link_flags(const char *pal,
                                                    bool need_math,
                                                    bool need_threads,
                                                    char **argv, int *ac) {
    if (need_math && (!pal || (strcmp(pal, "win32") != 0 && strcmp(pal, "baremetal") != 0 && strcmp(pal, "uefi") != 0))) {
        argv[(*ac)++] = (char *)"-lm";
    }
    if (need_threads && pal && strcmp(pal, "posix") == 0) {
        argv[(*ac)++] = (char *)"-lpthread";
    }
}

/* Compile the target's PAL C source (<repo_root>/<tinfo->rt_pal>) atomically
 * into <cache_dir>/pir_os_<safe_triple>.o (without _XOPEN_SOURCE so Win32/bare
 * compile cleanly). Returns false if tinfo->rt_pal is empty or build fails. */
static inline bool pir_common_compile_pal_obj_atomic(const char *tool_name,
                                                     const char *repo_root,
                                                     const char *cache_dir,
                                                     const PirCommonTargetInfo *tinfo,
                                                     char *out_obj, size_t out_sz) {
    if (!tinfo || !tinfo->rt_pal[0]) return false;
    char pal_src[PATH_MAX];
    snprintf(pal_src, sizeof(pal_src), "%s/%s", repo_root, tinfo->rt_pal);
    return pir_common_compile_rt_obj_atomic(tool_name, cache_dir, pal_src, "pir_os",
                                            tinfo->triple, tinfo->os, tinfo->arch,
                                            out_obj, out_sz);
}

#endif /* defined(__unix__) || defined(__APPLE__) */

#endif /* PIR_BRIDGE_COMMON_H */
