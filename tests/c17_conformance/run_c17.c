/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * ISO/IEC 9899:2018 (C17) Conformance Test Suite runner for cc-pir + pirc.
 *
 *   - Class A (atests/): Compile-only conformance & translation-limits tests
 *   - Class B (btests/): Negative compile-time syntax & constraint-violation tests
 *   - Class C (ctests/): Executable runtime conformance tests (incl. optional N/A)
 *   - Class L (ltests/): Multi-TU compilation, linkage, TLS, atomics, & ABI interop
 */

#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <regex.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
static void path_fmt(char *out, size_t out_sz, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, out_sz, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= out_sz) {
        fprintf(stderr, "Path buffer overflow (need %d, cap %zu)\n", n, out_sz);
        exit(2);
    }
}

static bool needs_rosetta_x64(const char *target) {
#if defined(__APPLE__) && defined(__aarch64__)
    return strncmp(target, "x86_64", 6) == 0 && strstr(target, "apple-darwin") != NULL;
#else
    (void)target;
    return false;
#endif
}

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} StrVec;

static void sv_init(StrVec *v) {
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

static void sv_push_dup(StrVec *v, const char *s) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 8;
        char **ni = (char **)realloc(v->items, ncap * sizeof(char *));
        if (!ni) {
            perror("realloc");
            exit(2);
        }
        v->items = ni;
        v->cap = ncap;
    }
    char *copy = strdup(s);
    if (!copy) {
        perror("strdup");
        exit(2);
    }
    v->items[v->len++] = copy;
}

static void sv_free(StrVec *v) {
    for (size_t i = 0; i < v->len; i++) {
        free(v->items[i]);
    }
    free(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static double now_monotonic(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0.0;
    }
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        /* continue */
    }
}

static bool dir_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void path_dirname(const char *path, char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", path);
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/') {
        out[--n] = '\0';
    }
    char *slash = strrchr(out, '/');
    if (!slash) {
        snprintf(out, out_sz, ".");
    } else if (slash == out) {
        out[1] = '\0';
    } else {
        *slash = '\0';
    }
}

static const char *path_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static void resolve_abs_path(const char *in, char *out, size_t out_sz) {
    char rp[PATH_MAX];
    if (realpath(in, rp) != NULL) {
        snprintf(out, out_sz, "%s", rp);
        return;
    }
    if (in[0] == '/') {
        snprintf(out, out_sz, "%s", in);
        return;
    }
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) != NULL) {
        path_fmt(out, out_sz, "%s/%s", cwd, in);
    } else {
        path_fmt(out, out_sz, "%s", in);
    }
}

static void remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return;
    }
    if (!S_ISDIR(st.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }
            char child[PATH_MAX];
            path_fmt(child, sizeof(child), "%s/%s", path, de->d_name);
            remove_tree(child);
        }
        closedir(d);
    }
    (void)rmdir(path);
}

static char *read_file_all(const char *path, size_t max_bytes, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (out_len) *out_len = 0;
        return strdup("");
    }
    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        fclose(f);
        exit(2);
    }
    for (;;) {
        size_t avail = cap - 1 - len;
        if (max_bytes > 0 && len >= max_bytes) {
            break;
        }
        if (max_bytes > 0 && avail > max_bytes - len) {
            avail = max_bytes - len;
        }
        if (avail == 0) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) {
                free(buf);
                fclose(f);
                exit(2);
            }
            buf = nb;
            continue;
        }
        size_t got = fread(buf + len, 1, avail, f);
        len += got;
        if (got == 0) {
            break;
        }
    }
    fclose(f);
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\0') buf[i] = ' ';
    }
    buf[len] = '\0';
    if (out_len) *out_len = len;
    return buf;
}

typedef struct {
    int rc;
    char *out;
    char *err;
} CmdResult;

static CmdResult run_cmd(char *const argv[], const char *cwd, double timeout_s, unsigned long seq_id) {
    CmdResult res;
    res.rc = -1;
    res.out = NULL;
    res.err = NULL;

    char out_file[PATH_MAX];
    char err_file[PATH_MAX];
    snprintf(out_file, sizeof(out_file), "%s/.cmd_out_%lu.tmp", cwd, seq_id);
    snprintf(err_file, sizeof(err_file), "%s/.cmd_err_%lu.tmp", cwd, seq_id);
    (void)unlink(out_file);
    (void)unlink(err_file);

    pid_t pid = fork();
    if (pid < 0) {
        res.rc = -1;
        res.out = strdup("");
        res.err = strdup("fork failed");
        return res;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        if (chdir(cwd) != 0) {
            _exit(126);
        }
        int fd_in = open("/dev/null", O_RDONLY);
        if (fd_in >= 0) {
            (void)dup2(fd_in, STDIN_FILENO);
            if (fd_in > STDERR_FILENO) close(fd_in);
        }
        int fd_out = open(out_file, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd_out >= 0) {
            (void)dup2(fd_out, STDOUT_FILENO);
            if (fd_out > STDERR_FILENO) close(fd_out);
        }
        int fd_err = open(err_file, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd_err >= 0) {
            (void)dup2(fd_err, STDERR_FILENO);
            if (fd_err > STDERR_FILENO) close(fd_err);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    (void)setpgid(pid, pid);

    double t0 = now_monotonic();
    int status = 0;
    bool timed_out = false;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            break;
        }
        if (w < 0 && errno != EINTR) {
            break;
        }
        if (timeout_s > 0.0 && (now_monotonic() - t0) >= timeout_s) {
            timed_out = true;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                /* retry */
            }
            break;
        }
        sleep_ms(4);
    }

    if (timed_out) {
        res.rc = -9;
        res.out = strdup("");
        res.err = strdup("TIMEOUT");
    } else {
        if (WIFEXITED(status)) {
            res.rc = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            res.rc = -WTERMSIG(status);
        } else {
            res.rc = -1;
        }
        res.out = read_file_all(out_file, 0, NULL);
        res.err = read_file_all(err_file, 0, NULL);
    }

    (void)unlink(out_file);
    (void)unlink(err_file);
    return res;
}

static void cmd_result_free(CmdResult *r) {
    free(r->out);
    free(r->err);
    r->out = NULL;
    r->err = NULL;
}

static void shlex_split_into(const char *s, StrVec *out) {
    size_t len = strlen(s);
    char *buf = (char *)malloc(len + 1);
    if (!buf) exit(2);

    size_t i = 0;
    while (i < len) {
        while (i < len && isspace((unsigned char)s[i])) i++;
        if (i >= len) break;
        size_t blen = 0;
        char quote = 0;
        while (i < len) {
            char c = s[i];
            if (quote == 0) {
                if (isspace((unsigned char)c)) break;
                if (c == '\'' || c == '"') {
                    quote = c;
                    i++;
                } else if (c == '\\' && i + 1 < len) {
                    buf[blen++] = s[i + 1];
                    i += 2;
                } else {
                    buf[blen++] = c;
                    i++;
                }
            } else if (quote == '\'') {
                if (c == '\'') {
                    quote = 0;
                    i++;
                } else {
                    buf[blen++] = c;
                    i++;
                }
            } else {
                if (c == '"') {
                    quote = 0;
                    i++;
                } else if (c == '\\' && i + 1 < len && (s[i + 1] == '"' || s[i + 1] == '\\')) {
                    buf[blen++] = s[i + 1];
                    i += 2;
                } else {
                    buf[blen++] = c;
                    i++;
                }
            }
        }
        buf[blen] = '\0';
        sv_push_dup(out, buf);
    }
    free(buf);
}

typedef struct {
    StrVec cflags;
    StrVec ref_cflags;
    StrVec ldflags;
    char expect[64];
} Directives;

static void directives_init(Directives *d) {
    sv_init(&d->cflags);
    sv_init(&d->ref_cflags);
    sv_init(&d->ldflags);
    d->expect[0] = '\0';
}

static void directives_free(Directives *d) {
    sv_free(&d->cflags);
    sv_free(&d->ref_cflags);
    sv_free(&d->ldflags);
}

static void parse_directives_file(const char *path, Directives *d) {
    size_t len = 0;
    char *head = read_file_all(path, 4096, &len);
    const char *p = head;
    while ((p = strstr(p, "/*")) != NULL) {
        const char *end = strstr(p + 2, "*/");
        if (!end) break;
        const char *q = p + 2;
        while (q < end && isspace((unsigned char)*q)) q++;
        if ((size_t)(end - q) > 4 &&
            (strncmp(q, "C17-", 4) == 0 || strncmp(q, "C99-", 4) == 0)) {
            q += 4;
            const char *kstart = q;
            while (q < end && (isupper((unsigned char)*q) || isdigit((unsigned char)*q) || *q == '_' || *q == '-')) {
                q++;
            }
            if (q > kstart && q < end && *q == ':') {
                size_t klen = (size_t)(q - kstart);
                char key[64];
                if (klen >= sizeof(key)) klen = sizeof(key) - 1;
                memcpy(key, kstart, klen);
                key[klen] = '\0';

                q++; /* skip ':' */
                while (q < end && isspace((unsigned char)*q)) q++;
                const char *vend = end;
                while (vend > q && isspace((unsigned char)vend[-1])) vend--;
                size_t vlen = (size_t)(vend - q);
                char *val = (char *)malloc(vlen + 1);
                if (!val) exit(2);
                memcpy(val, q, vlen);
                val[vlen] = '\0';

                if (strcmp(key, "CFLAGS") == 0) {
                    shlex_split_into(val, &d->cflags);
                } else if (strcmp(key, "REF-CFLAGS") == 0) {
                    shlex_split_into(val, &d->ref_cflags);
                } else if (strcmp(key, "LDFLAGS") == 0) {
                    shlex_split_into(val, &d->ldflags);
                } else if (strcmp(key, "EXPECT") == 0 && d->expect[0] == '\0') {
                    size_t i = 0;
                    for (; i < vlen && i + 1 < sizeof(d->expect); i++) {
                        d->expect[i] = (char)tolower((unsigned char)val[i]);
                    }
                    d->expect[i] = '\0';
                }
                free(val);
            }
        }
        p = end + 2;
    }
    free(head);
}

static void infer_section(const char *name, char *out, size_t out_sz) {
    char c0 = name[0];
    if ((c0 == 'a' || c0 == 'b' || c0 == 'c' || c0 == 'l') && isdigit((unsigned char)name[1])) {
        const char *p = name + 1;
        char digits[16];
        size_t dlen = 0;
        while (isdigit((unsigned char)*p) && dlen + 1 < sizeof(digits)) {
            digits[dlen++] = *p++;
        }
        digits[dlen] = '\0';
        if (*p == '_' && dlen > 0) {
            if (strcmp(digits, "7") == 0) {
                snprintf(out, out_sz, "7");
            } else if (dlen >= 2) {
                snprintf(out, out_sz, "%c.%s", digits[0], digits + 1);
            } else {
                snprintf(out, out_sz, "%s", digits);
            }
            return;
        }
    }
    snprintf(out, out_sz, "other");
}

typedef struct {
    char id[256];
    char cls;
    char section[32];
    char dir[PATH_MAX];
    StrVec files;
    Directives directives;
} TestCase;

typedef struct {
    TestCase *items;
    size_t len;
    size_t cap;
} TestVec;

static void tv_push(TestVec *v, const TestCase *tc) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 64;
        TestCase *ni = (TestCase *)realloc(v->items, ncap * sizeof(TestCase));
        if (!ni) exit(2);
        v->items = ni;
        v->cap = ncap;
    }
    v->items[v->len++] = *tc;
}

static int cmp_testcase(const void *a, const void *b) {
    const TestCase *ta = (const TestCase *)a;
    const TestCase *tb = (const TestCase *)b;
    if (ta->cls != tb->cls) return (int)(unsigned char)ta->cls - (int)(unsigned char)tb->cls;
    return strcmp(ta->id, tb->id);
}

static bool has_c_suffix(const char *name) {
    size_t n = strlen(name);
    return n > 2 && strcmp(name + n - 2, ".c") == 0;
}

static void collect_c_recursive(const char *dir, StrVec *out) {
    DIR *d = opendir(dir);
    if (!d) return;
    StrVec entries;
    sv_init(&entries);
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        sv_push_dup(&entries, de->d_name);
    }
    closedir(d);
    if (entries.len > 1) {
        qsort(entries.items, entries.len, sizeof(char *), cmp_cstr_ptr);
    }
    for (size_t i = 0; i < entries.len; i++) {
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir, entries.items[i]);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            collect_c_recursive(full, out);
        } else if (S_ISREG(st.st_mode) && has_c_suffix(entries.items[i])) {
            sv_push_dup(out, full);
        }
    }
    sv_free(&entries);
}

static bool in_strvec(const StrVec *v, const char *s) {
    for (size_t i = 0; i < v->len; i++) {
        if (strcmp(v->items[i], s) == 0) return true;
    }
    return false;
}

static const char *class_dir_name(char cls) {
    switch (cls) {
        case 'a': return "atests";
        case 'b': return "btests";
        case 'c': return "ctests";
        case 'l': return "ltests";
        default: return "";
    }
}

static void discover_tests(
    const char *suite_dir,
    const char *classes,
    size_t n_classes,
    const StrVec *sections,
    const regex_t *flt_re,
    bool has_flt,
    TestVec *out
) {
    for (size_t ci = 0; ci < n_classes; ci++) {
        char cls = classes[ci];
        char cdir[PATH_MAX];
        snprintf(cdir, sizeof(cdir), "%s/%s", suite_dir, class_dir_name(cls));
        if (!dir_exists(cdir)) continue;

        if (cls == 'l') {
            DIR *d = opendir(cdir);
            if (!d) continue;
            StrVec subdirs;
            sv_init(&subdirs);
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (de->d_name[0] == '.') continue;
                sv_push_dup(&subdirs, de->d_name);
            }
            closedir(d);
            if (subdirs.len > 1) {
                qsort(subdirs.items, subdirs.len, sizeof(char *), cmp_cstr_ptr);
            }
            for (size_t i = 0; i < subdirs.len; i++) {
                char entry[PATH_MAX];
                path_fmt(entry, sizeof(entry), "%s/%s", cdir, subdirs.items[i]);
                if (!dir_exists(entry)) continue;

                StrVec srcs;
                sv_init(&srcs);
                DIR *sd = opendir(entry);
                if (sd) {
                    struct dirent *sde;
                    while ((sde = readdir(sd)) != NULL) {
                        if (has_c_suffix(sde->d_name)) {
                            char sf[PATH_MAX];
                            path_fmt(sf, sizeof(sf), "%s/%s", entry, sde->d_name);
                            sv_push_dup(&srcs, sf);
                        }
                    }
                    closedir(sd);
                }
                if (srcs.len == 0) {
                    sv_free(&srcs);
                    continue;
                }
                if (srcs.len > 1) {
                    qsort(srcs.items, srcs.len, sizeof(char *), cmp_cstr_ptr);
                }

                const char *tid = subdirs.items[i];
                char sec[32];
                infer_section(tid, sec, sizeof(sec));
                if (sections->len > 0 && !in_strvec(sections, sec)) {
                    sv_free(&srcs);
                    continue;
                }
                if (has_flt && regexec(flt_re, tid, 0, NULL, 0) != 0) {
                    sv_free(&srcs);
                    continue;
                }

                TestCase tc;
                memset(&tc, 0, sizeof(tc));
                snprintf(tc.id, sizeof(tc.id), "%s", tid);
                tc.cls = cls;
                snprintf(tc.section, sizeof(tc.section), "%s", sec);
                snprintf(tc.dir, sizeof(tc.dir), "%s", entry);
                tc.files = srcs;
                directives_init(&tc.directives);
                for (size_t fi = 0; fi < tc.files.len; fi++) {
                    parse_directives_file(tc.files.items[fi], &tc.directives);
                }
                tv_push(out, &tc);
            }
            sv_free(&subdirs);
        } else {
            StrVec files;
            sv_init(&files);
            collect_c_recursive(cdir, &files);
            for (size_t i = 0; i < files.len; i++) {
                const char *base = path_basename(files.items[i]);
                char tid[256];
                size_t stem_len = strlen(base) - 2;
                if (stem_len >= sizeof(tid)) stem_len = sizeof(tid) - 1;
                memcpy(tid, base, stem_len);
                tid[stem_len] = '\0';

                char sec[32];
                infer_section(tid, sec, sizeof(sec));
                if (sections->len > 0 && !in_strvec(sections, sec)) continue;
                if (has_flt && regexec(flt_re, tid, 0, NULL, 0) != 0) continue;

                TestCase tc;
                memset(&tc, 0, sizeof(tc));
                snprintf(tc.id, sizeof(tc.id), "%s", tid);
                tc.cls = cls;
                snprintf(tc.section, sizeof(tc.section), "%s", sec);
                path_dirname(files.items[i], tc.dir, sizeof(tc.dir));
                sv_init(&tc.files);
                sv_push_dup(&tc.files, files.items[i]);
                directives_init(&tc.directives);
                parse_directives_file(files.items[i], &tc.directives);
                tv_push(out, &tc);
            }
            sv_free(&files);
        }
    }
    if (out->len > 1) {
        qsort(out->items, out->len, sizeof(TestCase), cmp_testcase);
    }
}

static void first_err_line(const char *text, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!text) return;
    const char *p = text;
    while (*p) {
        const char *eol = strchr(p, '\n');
        const char *line_end = eol ? eol : p + strlen(p);
        const char *s = p;
        while (s < line_end && isspace((unsigned char)*s)) s++;
        const char *e = line_end;
        while (e > s && isspace((unsigned char)e[-1])) e--;
        if (e > s) {
            size_t n = (size_t)(e - s);
            if (n > 260) n = 260;
            if (n >= out_sz) n = out_sz - 1;
            memcpy(out, s, n);
            out[n] = '\0';
            return;
        }
        if (!eol) break;
        p = eol + 1;
    }
}

static void find_fail_line(const char *rout, const char *rerr, char *out, size_t out_sz) {
    if (rout) {
        const char *p = rout;
        while (*p) {
            const char *eol = strchr(p, '\n');
            const char *line_end = eol ? eol : p + strlen(p);
            size_t llen = (size_t)(line_end - p);
            char *tmp = (char *)malloc(llen + 1);
            if (!tmp) exit(2);
            memcpy(tmp, p, llen);
            tmp[llen] = '\0';
            if (strstr(tmp, "   * FAIL") != NULL) {
                char *s = tmp;
                while (*s && isspace((unsigned char)*s)) s++;
                char *e = s + strlen(s);
                while (e > s && isspace((unsigned char)e[-1])) e--;
                *e = '\0';
                snprintf(out, out_sz, "%.240s", s);
                free(tmp);
                return;
            }
            free(tmp);
            if (!eol) break;
            p = eol + 1;
        }
    }
    first_err_line((rout && rout[0]) ? rout : rerr, out, out_sz);
}

typedef struct {
    char id[256];
    char cls;
    char section[32];
    char opt[16];
    char status[16];
    char phase[32];
    char detail[320];
} TestResult;

typedef struct {
    char suite_dir[PATH_MAX];
    char compiler[PATH_MAX];
    char slimcc[PATH_MAX];
    char pirc[PATH_MAX];
    char target[128];
    char std[32];
    double timeout_s;
    bool verify_pir;
    bool verbose;
} RunnerCfg;

static void build_compile_cmd(
    StrVec *cmd,
    const RunnerCfg *cfg,
    const char *tu_compiler,
    const char *opt,
    const char *src,
    const char *out_path,
    const char *test_dir,
    const StrVec *extra_flags,
    const char *mode
) {
    char buf[PATH_MAX + 64];
    if (strcmp(tu_compiler, "slimcc") == 0) {
        sv_push_dup(cmd, cfg->slimcc);
        snprintf(buf, sizeof(buf), "--pirc=%s", cfg->pirc);
        sv_push_dup(cmd, buf);
        snprintf(buf, sizeof(buf), "--target=%s", cfg->target);
        sv_push_dup(cmd, buf);
        snprintf(buf, sizeof(buf), "-std=%s", cfg->std);
        sv_push_dup(cmd, buf);
        sv_push_dup(cmd, opt);
        sv_push_dup(cmd, "-I");
        sv_push_dup(cmd, cfg->suite_dir);
        sv_push_dup(cmd, "-I");
        sv_push_dup(cmd, test_dir);
        for (size_t i = 0; i < extra_flags->len; i++) {
            sv_push_dup(cmd, extra_flags->items[i]);
        }
        if (strcmp(mode, "pir") == 0) {
            sv_push_dup(cmd, "--emit-pir");
            sv_push_dup(cmd, "-S");
            sv_push_dup(cmd, src);
            sv_push_dup(cmd, "-o");
            sv_push_dup(cmd, out_path);
        } else if (strcmp(mode, "obj") == 0) {
            sv_push_dup(cmd, "-c");
            sv_push_dup(cmd, src);
            sv_push_dup(cmd, "-o");
            sv_push_dup(cmd, out_path);
        } else {
            sv_push_dup(cmd, src);
            sv_push_dup(cmd, "-o");
            sv_push_dup(cmd, out_path);
        }
    } else {
        sv_push_dup(cmd, tu_compiler);
        snprintf(buf, sizeof(buf), "-std=%s", cfg->std);
        sv_push_dup(cmd, buf);
        sv_push_dup(cmd, "-pedantic-errors");
        sv_push_dup(cmd, opt);
        if (strstr(path_basename(tu_compiler), "clang") != NULL) {
            sv_push_dup(cmd, "-target");
            sv_push_dup(cmd, cfg->target);
            sv_push_dup(cmd, "-Wno-unused-function");
        }
        sv_push_dup(cmd, "-I");
        sv_push_dup(cmd, cfg->suite_dir);
        sv_push_dup(cmd, "-I");
        sv_push_dup(cmd, test_dir);
        for (size_t i = 0; i < extra_flags->len; i++) {
            sv_push_dup(cmd, extra_flags->items[i]);
        }
        if (strcmp(mode, "obj") == 0) {
            sv_push_dup(cmd, "-c");
            sv_push_dup(cmd, src);
            sv_push_dup(cmd, "-o");
            sv_push_dup(cmd, out_path);
        } else {
            sv_push_dup(cmd, src);
            sv_push_dup(cmd, "-o");
            sv_push_dup(cmd, out_path);
        }
    }
    if (cmd->len == cmd->cap) {
        size_t ncap = cmd->cap ? cmd->cap * 2 : 16;
        char **ni = (char **)realloc(cmd->items, ncap * sizeof(char *));
        if (!ni) exit(2);
        cmd->items = ni;
        cmd->cap = ncap;
    }
    cmd->items[cmd->len] = NULL;
}

static CmdResult run_strvec(StrVec *v, const char *cwd, double timeout_s, unsigned long *seq) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 16;
        char **ni = (char **)realloc(v->items, ncap * sizeof(char *));
        if (!ni) exit(2);
        v->items = ni;
        v->cap = ncap;
    }
    v->items[v->len] = NULL;
    return run_cmd(v->items, cwd, timeout_s, (*seq)++);
}

static TestResult make_res(const TestCase *tc, const char *opt, const char *status, const char *phase, const char *detail) {
    TestResult r;
    memset(&r, 0, sizeof(r));
    snprintf(r.id, sizeof(r.id), "%s", tc->id);
    r.cls = tc->cls;
    snprintf(r.section, sizeof(r.section), "%s", tc->section);
    snprintf(r.opt, sizeof(r.opt), "%s", opt);
    snprintf(r.status, sizeof(r.status), "%s", status);
    snprintf(r.phase, sizeof(r.phase), "%s", phase);
    snprintf(r.detail, sizeof(r.detail), "%s", detail ? detail : "");
    return r;
}

static pthread_mutex_t g_tmp_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned long g_tmp_seq = 0;

static bool make_temp_dir(const char *tmpbase, const char *prefix, char *out, size_t out_sz) {
    pid_t pid = getpid();
    for (int tries = 0; tries < 1000; tries++) {
        pthread_mutex_lock(&g_tmp_mu);
        unsigned long seq = ++g_tmp_seq;
        pthread_mutex_unlock(&g_tmp_mu);
        snprintf(out, out_sz, "%s/%s_%ld_%lu", tmpbase, prefix, (long)pid, seq);
        if (mkdir(out, 0700) == 0) {
            return true;
        }
        if (errno != EEXIST) {
            return false;
        }
    }
    return false;
}

static TestResult run_single_test(const TestCase *tc, const char *opt, const RunnerCfg *cfg) {
    StrVec extra_cflags;
    sv_init(&extra_cflags);
    for (size_t i = 0; i < tc->directives.cflags.len; i++) {
        sv_push_dup(&extra_cflags, tc->directives.cflags.items[i]);
    }
    if (strcmp(cfg->compiler, "slimcc") != 0) {
        for (size_t i = 0; i < tc->directives.ref_cflags.len; i++) {
            sv_push_dup(&extra_cflags, tc->directives.ref_cflags.items[i]);
        }
    }

    const char *tmpbase = getenv("TMPDIR");
    if (!tmpbase || !tmpbase[0]) tmpbase = "/tmp";
    char prefix[300];
    snprintf(prefix, sizeof(prefix), "c17_%s", tc->id);
    char work[PATH_MAX];
    if (!make_temp_dir(tmpbase, prefix, work, sizeof(work))) {
        sv_free(&extra_cflags);
        return make_res(tc, opt, "FAIL", "setup", "mkdir temp dir failed");
    }

    unsigned long seq = 0;
    TestResult res;
    char detail[320];
    const char *arch = (strncmp(cfg->target, "aarch64", 7) == 0) ? "arm64" : "x86_64";

    if (cfg->verify_pir && strcmp(cfg->compiler, "slimcc") == 0 &&
        (tc->cls == 'a' || tc->cls == 'c' || tc->cls == 'l')) {
        for (size_t idx = 0; idx < tc->files.len; idx++) {
            const char *src = tc->files.items[idx];
            if (strstr(path_basename(src), "clang_tu") != NULL) continue;
            char pir_out[PATH_MAX];
            path_fmt(pir_out, sizeof(pir_out), "%s/tu_%zu.pir", work, idx);
            StrVec cmd;
            sv_init(&cmd);
            build_compile_cmd(&cmd, cfg, cfg->compiler, opt, src, pir_out, tc->dir, &extra_cflags, "pir");
            CmdResult cr = run_strvec(&cmd, work, cfg->timeout_s, &seq);
            sv_free(&cmd);
            if (cr.rc != 0) {
                first_err_line((cr.err && cr.err[0]) ? cr.err : cr.out, detail, sizeof(detail));
                cmd_result_free(&cr);
                res = make_res(tc, opt, "FAIL", "emit_pir", detail);
                goto cleanup;
            }
            cmd_result_free(&cr);

            StrVec vcmd;
            sv_init(&vcmd);
            sv_push_dup(&vcmd, cfg->pirc);
            sv_push_dup(&vcmd, "--verify-hir");
            sv_push_dup(&vcmd, pir_out);
            CmdResult vr = run_strvec(&vcmd, work, cfg->timeout_s, &seq);
            sv_free(&vcmd);
            if (vr.rc != 0) {
                first_err_line((vr.err && vr.err[0]) ? vr.err : vr.out, detail, sizeof(detail));
                cmd_result_free(&vr);
                res = make_res(tc, opt, "FAIL", "verify_hir", detail);
                goto cleanup;
            }
            cmd_result_free(&vr);
        }
    }

    /* --- Class A: compile-only --- */
    if (tc->cls == 'a') {
        char obj[PATH_MAX];
        path_fmt(obj, sizeof(obj), "%s/%s.o", work, tc->id);
        StrVec cmd;
        sv_init(&cmd);
        build_compile_cmd(&cmd, cfg, cfg->compiler, opt, tc->files.items[0], obj, tc->dir, &extra_cflags, "obj");
        CmdResult cr = run_strvec(&cmd, work, cfg->timeout_s, &seq);
        sv_free(&cmd);
        if (cr.rc == 0) {
            cmd_result_free(&cr);
            res = make_res(tc, opt, "PASS", "ok", "");
            goto cleanup;
        }
        const char *phase = (cr.rc == -9 && strcmp(cr.err, "TIMEOUT") == 0) ? "timeout" : "compile";
        first_err_line((cr.err && cr.err[0]) ? cr.err : cr.out, detail, sizeof(detail));
        cmd_result_free(&cr);
        res = make_res(tc, opt, "FAIL", phase, detail);
        goto cleanup;
    }

    /* --- Class B: compile-reject --- */
    if (tc->cls == 'b') {
        char obj[PATH_MAX];
        path_fmt(obj, sizeof(obj), "%s/%s.o", work, tc->id);
        StrVec cmd;
        sv_init(&cmd);
        build_compile_cmd(&cmd, cfg, cfg->compiler, opt, tc->files.items[0], obj, tc->dir, &extra_cflags, "obj");
        CmdResult cr = run_strvec(&cmd, work, cfg->timeout_s, &seq);
        sv_free(&cmd);
        if (cr.rc == -9 && strcmp(cr.err, "TIMEOUT") == 0) {
            cmd_result_free(&cr);
            res = make_res(tc, opt, "FAIL", "timeout", "TIMEOUT");
            goto cleanup;
        }
        if (cr.rc < 0) {
            char fl[280];
            first_err_line((cr.err && cr.err[0]) ? cr.err : cr.out, fl, sizeof(fl));
            snprintf(detail, sizeof(detail), "signal %d: %s", -cr.rc, fl);
            cmd_result_free(&cr);
            res = make_res(tc, opt, "FAIL", "compiler_crash", detail);
            goto cleanup;
        }
        if (cr.rc == 0) {
            char up_std[32];
            size_t si = 0;
            for (; cfg->std[si] && si + 1 < sizeof(up_std); si++) {
                up_std[si] = (char)toupper((unsigned char)cfg->std[si]);
            }
            up_std[si] = '\0';
            snprintf(detail, sizeof(detail), "illegal %s program accepted", up_std);
            cmd_result_free(&cr);
            res = make_res(tc, opt, "FAIL", "missed_error", detail);
            goto cleanup;
        }
        cmd_result_free(&cr);
        res = make_res(tc, opt, "PASS", "rejected", "");
        goto cleanup;
    }

    /* --- Class C: executable --- */
    if (tc->cls == 'c') {
        char obj[PATH_MAX];
        path_fmt(obj, sizeof(obj), "%s/%s.o", work, tc->id);
        StrVec cmd;
        sv_init(&cmd);
        build_compile_cmd(&cmd, cfg, cfg->compiler, opt, tc->files.items[0], obj, tc->dir, &extra_cflags, "obj");
        CmdResult cr = run_strvec(&cmd, work, cfg->timeout_s, &seq);
        sv_free(&cmd);
        if (cr.rc != 0) {
            const char *phase = (cr.rc == -9 && strcmp(cr.err, "TIMEOUT") == 0) ? "timeout" : "compile";
            first_err_line((cr.err && cr.err[0]) ? cr.err : cr.out, detail, sizeof(detail));
            cmd_result_free(&cr);
            res = make_res(tc, opt, "FAIL", phase, detail);
            goto cleanup;
        }
        cmd_result_free(&cr);

        char exe[PATH_MAX];
        path_fmt(exe, sizeof(exe), "%s/%s.bin", work, tc->id);
        StrVec lcmd;
        sv_init(&lcmd);
        sv_push_dup(&lcmd, "cc");
        if (strstr(cfg->target, "apple-darwin") != NULL) {
            sv_push_dup(&lcmd, "-arch");
            sv_push_dup(&lcmd, arch);
        }
        sv_push_dup(&lcmd, obj);
        sv_push_dup(&lcmd, "-lm");
        for (size_t i = 0; i < tc->directives.ldflags.len; i++) {
            sv_push_dup(&lcmd, tc->directives.ldflags.items[i]);
        }
        sv_push_dup(&lcmd, "-o");
        sv_push_dup(&lcmd, exe);
        CmdResult lr = run_strvec(&lcmd, work, cfg->timeout_s, &seq);
        sv_free(&lcmd);
        if (lr.rc != 0) {
            first_err_line((lr.err && lr.err[0]) ? lr.err : lr.out, detail, sizeof(detail));
            cmd_result_free(&lr);
            res = make_res(tc, opt, "FAIL", "link", detail);
            goto cleanup;
        }
        cmd_result_free(&lr);

        StrVec rcmd;
        sv_init(&rcmd);
        if (needs_rosetta_x64(cfg->target)) {
            sv_push_dup(&rcmd, "arch");
            sv_push_dup(&rcmd, "-x86_64");
        }
        sv_push_dup(&rcmd, exe);
        CmdResult rr = run_strvec(&rcmd, work, cfg->timeout_s, &seq);
        sv_free(&rcmd);

        if (rr.rc == -9 && strcmp(rr.err, "TIMEOUT") == 0) {
            cmd_result_free(&rr);
            res = make_res(tc, opt, "FAIL", "timeout", "runtime TIMEOUT");
            goto cleanup;
        }
        if (strcmp(tc->directives.expect, "exit-zero") == 0) {
            if (rr.rc == 0) {
                cmd_result_free(&rr);
                res = make_res(tc, opt, "PASS", "ok", "");
                goto cleanup;
            }
            char fl[280];
            first_err_line((rr.out && rr.out[0]) ? rr.out : rr.err, fl, sizeof(fl));
            snprintf(detail, sizeof(detail), "rc=%d %s", rr.rc, fl);
            cmd_result_free(&rr);
            res = make_res(tc, opt, "FAIL", "runtime_failed", detail);
            goto cleanup;
        }
        if (rr.rc < 0) {
            char fl[280];
            first_err_line((rr.err && rr.err[0]) ? rr.err : rr.out, fl, sizeof(fl));
            snprintf(detail, sizeof(detail), "signal %d: %s", -rr.rc, fl);
            cmd_result_free(&rr);
            res = make_res(tc, opt, "FAIL", "runtime_crash", detail);
            goto cleanup;
        }
        if (rr.rc != 0 || strstr(rr.out, "**** ") != NULL) {
            char fl[260];
            find_fail_line(rr.out, rr.err, fl, sizeof(fl));
            snprintf(detail, sizeof(detail), "rc=%d %s", rr.rc, fl);
            cmd_result_free(&rr);
            res = make_res(tc, opt, "FAIL", "runtime_failed", detail);
            goto cleanup;
        }
        if (strstr(rr.out, "++++ ") != NULL && strstr(rr.out, " NOT-APPLICABLE ") != NULL) {
            cmd_result_free(&rr);
            res = make_res(tc, opt, "NA", "not_applicable", "");
            goto cleanup;
        }
        if (strstr(rr.out, "==== ") != NULL && strstr(rr.out, " PASSED ") != NULL) {
            cmd_result_free(&rr);
            res = make_res(tc, opt, "PASS", "ok", "");
            goto cleanup;
        }
        first_err_line((rr.out && rr.out[0]) ? rr.out : rr.err, detail, sizeof(detail));
        cmd_result_free(&rr);
        res = make_res(tc, opt, "FAIL", "no_banner", detail);
        goto cleanup;
    }

    /* --- Class L: multi-TU --- */
    {
        StrVec objs;
        sv_init(&objs);
        for (size_t idx = 0; idx < tc->files.len; idx++) {
            const char *src = tc->files.items[idx];
            char obj[PATH_MAX];
            path_fmt(obj, sizeof(obj), "%s/tu_%zu.o", work, idx);
            const char *tu_comp = (strstr(path_basename(src), "clang_tu") != NULL &&
                                   strcmp(cfg->compiler, "slimcc") == 0)
                                      ? "clang"
                                      : cfg->compiler;
            StrVec cmd;
            sv_init(&cmd);
            build_compile_cmd(&cmd, cfg, tu_comp, opt, src, obj, tc->dir, &extra_cflags, "obj");
            CmdResult cr = run_strvec(&cmd, work, cfg->timeout_s, &seq);
            sv_free(&cmd);
            if (cr.rc != 0) {
                char fl[260];
                first_err_line((cr.err && cr.err[0]) ? cr.err : cr.out, fl, sizeof(fl));
                snprintf(detail, sizeof(detail), "%s: %s", path_basename(src), fl);
                cmd_result_free(&cr);
                sv_free(&objs);
                res = make_res(tc, opt, "FAIL", "compile", detail);
                goto cleanup;
            }
            cmd_result_free(&cr);
            sv_push_dup(&objs, obj);
        }

        char exe[PATH_MAX];
        path_fmt(exe, sizeof(exe), "%s/%s.bin", work, tc->id);
        StrVec lcmd;
        sv_init(&lcmd);
        sv_push_dup(&lcmd, "cc");
        if (strstr(cfg->target, "apple-darwin") != NULL) {
            sv_push_dup(&lcmd, "-arch");
            sv_push_dup(&lcmd, arch);
        }
        for (size_t i = 0; i < objs.len; i++) {
            sv_push_dup(&lcmd, objs.items[i]);
        }
        sv_push_dup(&lcmd, "-lm");
        for (size_t i = 0; i < tc->directives.ldflags.len; i++) {
            sv_push_dup(&lcmd, tc->directives.ldflags.items[i]);
        }
        sv_push_dup(&lcmd, "-o");
        sv_push_dup(&lcmd, exe);
        CmdResult lr = run_strvec(&lcmd, work, cfg->timeout_s, &seq);
        sv_free(&lcmd);
        sv_free(&objs);

        if (strcmp(tc->directives.expect, "fail-link") == 0 || strstr(tc->id, "_neg_") != NULL) {
            if (lr.rc != 0) {
                cmd_result_free(&lr);
                res = make_res(tc, opt, "PASS", "link_rejected", "");
                goto cleanup;
            }
            cmd_result_free(&lr);
            res = make_res(tc, opt, "FAIL", "missed_link_error", "illegal multi-TU program linked cleanly");
            goto cleanup;
        }
        if (lr.rc != 0) {
            first_err_line((lr.err && lr.err[0]) ? lr.err : lr.out, detail, sizeof(detail));
            cmd_result_free(&lr);
            res = make_res(tc, opt, "FAIL", "link", detail);
            goto cleanup;
        }
        cmd_result_free(&lr);

        StrVec rcmd;
        sv_init(&rcmd);
        if (needs_rosetta_x64(cfg->target)) {
            sv_push_dup(&rcmd, "arch");
            sv_push_dup(&rcmd, "-x86_64");
        }
        sv_push_dup(&rcmd, exe);
        CmdResult rr = run_strvec(&rcmd, work, cfg->timeout_s, &seq);
        sv_free(&rcmd);

        if (rr.rc == 0 && strstr(rr.out, "==== ") != NULL && strstr(rr.out, " PASSED ") != NULL) {
            cmd_result_free(&rr);
            res = make_res(tc, opt, "PASS", "ok", "");
            goto cleanup;
        }
        char fl[260];
        find_fail_line(rr.out, rr.err, fl, sizeof(fl));
        snprintf(detail, sizeof(detail), "rc=%d %s", rr.rc, fl);
        const char *phase = (rr.rc >= 0) ? "runtime_failed" : "runtime_crash";
        cmd_result_free(&rr);
        res = make_res(tc, opt, "FAIL", phase, detail);
    }

cleanup:
    remove_tree(work);
    sv_free(&extra_cflags);
    return res;
}

typedef struct {
    const TestCase *tc;
    const char *opt;
} WorkItem;

typedef struct {
    const RunnerCfg *cfg;
    const WorkItem *items;
    size_t n_items;
    TestResult *results;
    size_t next_idx;
    pthread_mutex_t mu;
} PoolState;

static void *worker_main(void *arg) {
    PoolState *ps = (PoolState *)arg;
    for (;;) {
        pthread_mutex_lock(&ps->mu);
        size_t idx = ps->next_idx++;
        pthread_mutex_unlock(&ps->mu);
        if (idx >= ps->n_items) break;

        TestResult r = run_single_test(ps->items[idx].tc, ps->items[idx].opt, ps->cfg);

        pthread_mutex_lock(&ps->mu);
        ps->results[idx] = r;
        if (ps->cfg->verbose && strcmp(r.status, "FAIL") == 0) {
            printf("  FAIL [%s] %s (%s): %s\n", r.opt, r.id, r.phase, r.detail);
            fflush(stdout);
        }
        pthread_mutex_unlock(&ps->mu);
    }
    return NULL;
}

static int cmp_result(const void *a, const void *b) {
    const TestResult *ra = (const TestResult *)a;
    const TestResult *rb = (const TestResult *)b;
    int c = strcmp(ra->opt, rb->opt);
    if (c != 0) return c;
    if (ra->cls != rb->cls) return (int)(unsigned char)ra->cls - (int)(unsigned char)rb->cls;
    return strcmp(ra->id, rb->id);
}

typedef struct {
    char cls;
    char key[64];
    int pass;
    int total;
} GroupCount;

static int cmp_group_key(const void *a, const void *b) {
    const GroupCount *ga = (const GroupCount *)a;
    const GroupCount *gb = (const GroupCount *)b;
    if (ga->cls != gb->cls) return (int)(unsigned char)ga->cls - (int)(unsigned char)gb->cls;
    return strcmp(ga->key, gb->key);
}

static int cmp_group_desc(const void *a, const void *b) {
    const GroupCount *ga = (const GroupCount *)a;
    const GroupCount *gb = (const GroupCount *)b;
    if (ga->total != gb->total) return gb->total - ga->total;
    return cmp_group_key(a, b);
}

static void group_add(GroupCount **arr, size_t *len, size_t *cap, char cls, const char *key, bool is_pass) {
    for (size_t i = 0; i < *len; i++) {
        if ((*arr)[i].cls == cls && strcmp((*arr)[i].key, key) == 0) {
            (*arr)[i].total++;
            if (is_pass) (*arr)[i].pass++;
            return;
        }
    }
    if (*len == *cap) {
        size_t ncap = *cap ? *cap * 2 : 32;
        GroupCount *na = (GroupCount *)realloc(*arr, ncap * sizeof(GroupCount));
        if (!na) exit(2);
        *arr = na;
        *cap = ncap;
    }
    GroupCount *g = &(*arr)[(*len)++];
    g->cls = cls;
    snprintf(g->key, sizeof(g->key), "%s", key);
    g->pass = is_pass ? 1 : 0;
    g->total = 1;
}

static void json_write_str(FILE *f, const char *s) {
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"':  fputs("\\\"", f); break;
            case '\\': fputs("\\\\", f); break;
            case '\b': fputs("\\b", f); break;
            case '\f': fputs("\\f", f); break;
            case '\n': fputs("\\n", f); break;
            case '\r': fputs("\\r", f); break;
            case '\t': fputs("\\t", f); break;
            default:
                if (*p < 0x20) {
                    fprintf(f, "\\u%04x", (unsigned)*p);
                } else {
                    fputc((int)*p, f);
                }
                break;
        }
    }
    fputc('"', f);
}

static void detect_suite_dir(const char *argv0, char *suite_dir, size_t sz) {
    char rp[PATH_MAX];
    if (realpath(argv0, rp) != NULL) {
        char d[PATH_MAX];
        path_dirname(rp, d, sizeof(d));
        char probe[PATH_MAX];
        path_fmt(probe, sizeof(probe), "%s/ctests", d);
        if (dir_exists(probe)) {
            path_fmt(suite_dir, sz, "%s", d);
            return;
        }
    }
    if (dir_exists("tests/c17_conformance/ctests")) {
        resolve_abs_path("tests/c17_conformance", suite_dir, sz);
        return;
    }
    resolve_abs_path(".", suite_dir, sz);
}

static void print_usage(void) {
    printf(
        "Usage: run_c17 [options]\n"
        "Run ISO C17 Conformance Suite on cc-pir + pirc\n\n"
        "Options:\n"
        "  --classes LIST     Comma-separated classes (a,b,c,l) [default: a,b,c,l]\n"
        "  --sections LIST    Comma-separated ISO C sections (e.g. 5.1,6.5,6.7,7)\n"
        "  --filter REGEX     Regex filter on test ID\n"
        "  --std STD          C standard mode: c17, c11, c99 [default: c17]\n"
        "  --opt OPT          Optimization level: O0, O1, O2, -O0, -O1, -O2, all [default: O2]\n"
        "  --target TRIPLE    Target triple [default: host]\n"
        "  --compiler COMP    'slimcc' or reference host C compiler (e.g. 'clang') [default: slimcc]\n"
        "  --slimcc PATH      Path to cc-pir binary\n"
        "  --pirc PATH        Path to pirc binary\n"
        "  --verify-pir       Also verify emitted PIR HIR with pirc --verify-hir\n"
        "  --jobs N, -j N     Parallel worker count\n"
        "  --timeout SECS     Per-command timeout in seconds [default: 15.0]\n"
        "  --json FILE        Write JSON report to file\n"
        "  --verbose, -v      Print every failure detail\n"
        "  -h, --help         Show this help message\n"
    );
}

static bool match_opt_val(int argc, char **argv, int *i, const char *name, const char **val) {
    size_t nlen = strlen(name);
    if (strcmp(argv[*i], name) == 0) {
        if (*i + 1 >= argc) {
            fprintf(stderr, "Missing value for %s\n", name);
            exit(2);
        }
        *val = argv[++(*i)];
        return true;
    }
    if (strncmp(argv[*i], name, nlen) == 0 && argv[*i][nlen] == '=') {
        *val = argv[*i] + nlen + 1;
        return true;
    }
    return false;
}

int main(int argc, char **argv) {
    RunnerCfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    detect_suite_dir(argv[0], cfg.suite_dir, sizeof(cfg.suite_dir));

    char parent1[PATH_MAX], root_dir[PATH_MAX];
    path_dirname(cfg.suite_dir, parent1, sizeof(parent1));
    path_dirname(parent1, root_dir, sizeof(root_dir));

    snprintf(cfg.compiler, sizeof(cfg.compiler), "slimcc");
    path_fmt(cfg.slimcc, sizeof(cfg.slimcc), "%s/frontends/cc-pir/cc-pir", root_dir);
    path_fmt(cfg.pirc, sizeof(cfg.pirc), "%s/build/pirc", root_dir);
    /* Default target triple matches host OS and architecture. */
#if defined(__APPLE__) && defined(__aarch64__)
    snprintf(cfg.target, sizeof(cfg.target), "aarch64-apple-darwin");
#elif defined(__APPLE__) && defined(__x86_64__)
    snprintf(cfg.target, sizeof(cfg.target), "x86_64-apple-darwin");
#elif defined(__linux__) && defined(__aarch64__)
    snprintf(cfg.target, sizeof(cfg.target), "aarch64-unknown-linux-gnu");
#elif defined(__linux__) && defined(__x86_64__)
    snprintf(cfg.target, sizeof(cfg.target), "x86_64-unknown-linux-gnu");
#else
    snprintf(cfg.target, sizeof(cfg.target), "aarch64-apple-darwin");
#endif
    snprintf(cfg.std, sizeof(cfg.std), "c17");
    cfg.timeout_s = 15.0;
    cfg.verify_pir = false;
    cfg.verbose = false;

    const char *classes_arg = "a,b,c,l";
    const char *sections_arg = "";
    const char *filter_arg = "";
    const char *opt_arg = "O2";
    const char *json_out = "";
#ifdef _SC_NPROCESSORS_ONLN
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int jobs = (ncpu > 0) ? (int)ncpu : 4;
#else
    int jobs = 8;
#endif

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        } else if (match_opt_val(argc, argv, &i, "--classes", &val)) {
            classes_arg = val;
        } else if (match_opt_val(argc, argv, &i, "--sections", &val)) {
            sections_arg = val;
        } else if (match_opt_val(argc, argv, &i, "--filter", &val)) {
            filter_arg = val;
        } else if (match_opt_val(argc, argv, &i, "--std", &val)) {
            if (strcmp(val, "c17") != 0 && strcmp(val, "c11") != 0 && strcmp(val, "c99") != 0) {
                fprintf(stderr, "Invalid --std '%s' (expected c17, c11, c99)\n", val);
                return 2;
            }
            snprintf(cfg.std, sizeof(cfg.std), "%s", val);
        } else if (match_opt_val(argc, argv, &i, "--opt", &val)) {
            opt_arg = val;
        } else if (match_opt_val(argc, argv, &i, "--target", &val)) {
            snprintf(cfg.target, sizeof(cfg.target), "%s", val);
        } else if (match_opt_val(argc, argv, &i, "--compiler", &val)) {
            snprintf(cfg.compiler, sizeof(cfg.compiler), "%s", val);
        } else if (match_opt_val(argc, argv, &i, "--slimcc", &val)) {
            resolve_abs_path(val, cfg.slimcc, sizeof(cfg.slimcc));
        } else if (match_opt_val(argc, argv, &i, "--pirc", &val)) {
            resolve_abs_path(val, cfg.pirc, sizeof(cfg.pirc));
        } else if (strcmp(argv[i], "--verify-pir") == 0) {
            cfg.verify_pir = true;
        } else if (match_opt_val(argc, argv, &i, "--jobs", &val) || match_opt_val(argc, argv, &i, "-j", &val)) {
            jobs = atoi(val);
            if (jobs < 1) jobs = 1;
        } else if (match_opt_val(argc, argv, &i, "--timeout", &val)) {
            cfg.timeout_s = strtod(val, NULL);
        } else if (match_opt_val(argc, argv, &i, "--json", &val)) {
            json_out = val;
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            cfg.verbose = true;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage();
            return 2;
        }
    }

    char classes[8];
    size_t n_classes = 0;
    {
        char *copy = strdup(classes_arg);
        char *p = copy;
        while (*p) {
            char *comma = strchr(p, ',');
            if (comma) *comma = '\0';
            while (*p && isspace((unsigned char)*p)) p++;
            char c = (char)tolower((unsigned char)*p);
            if (c == 'a' || c == 'b' || c == 'c' || c == 'l') {
                if (n_classes < sizeof(classes)) classes[n_classes++] = c;
            }
            if (!comma) break;
            p = comma + 1;
        }
        free(copy);
    }

    StrVec sections;
    sv_init(&sections);
    if (sections_arg[0]) {
        char *copy = strdup(sections_arg);
        char *p = copy;
        while (*p) {
            char *comma = strchr(p, ',');
            if (comma) *comma = '\0';
            while (*p && isspace((unsigned char)*p)) p++;
            char *e = p + strlen(p);
            while (e > p && isspace((unsigned char)e[-1])) *--e = '\0';
            if (*p) sv_push_dup(&sections, p);
            if (!comma) break;
            p = comma + 1;
        }
        free(copy);
    }

    regex_t flt_re;
    bool has_flt = false;
    if (filter_arg[0]) {
        if (regcomp(&flt_re, filter_arg, REG_EXTENDED | REG_ICASE | REG_NOSUB) != 0) {
            fprintf(stderr, "Invalid --filter regex: %s\n", filter_arg);
            sv_free(&sections);
            return 2;
        }
        has_flt = true;
    }

    const char *opt_levels[3];
    size_t n_opts = 0;
    if (strcmp(opt_arg, "all") == 0) {
        opt_levels[0] = "-O0";
        opt_levels[1] = "-O1";
        opt_levels[2] = "-O2";
        n_opts = 3;
    } else if (strcmp(opt_arg, "O0") == 0 || strcmp(opt_arg, "-O0") == 0) {
        opt_levels[0] = "-O0";
        n_opts = 1;
    } else if (strcmp(opt_arg, "O1") == 0 || strcmp(opt_arg, "-O1") == 0) {
        opt_levels[0] = "-O1";
        n_opts = 1;
    } else if (strcmp(opt_arg, "O2") == 0 || strcmp(opt_arg, "-O2") == 0) {
        opt_levels[0] = "-O2";
        n_opts = 1;
    } else {
        fprintf(stderr, "Invalid --opt '%s'\n", opt_arg);
        if (has_flt) regfree(&flt_re);
        sv_free(&sections);
        return 2;
    }

    TestVec tests = {NULL, 0, 0};
    discover_tests(cfg.suite_dir, classes, n_classes, &sections, &flt_re, has_flt, &tests);
    if (has_flt) regfree(&flt_re);
    sv_free(&sections);

    size_t n_work = tests.len * n_opts;
    WorkItem *work_items = (WorkItem *)calloc(n_work ? n_work : 1, sizeof(WorkItem));
    TestResult *results = (TestResult *)calloc(n_work ? n_work : 1, sizeof(TestResult));
    if (!work_items || !results) exit(2);

    size_t wi = 0;
    for (size_t oi = 0; oi < n_opts; oi++) {
        for (size_t ti = 0; ti < tests.len; ti++) {
            work_items[wi].tc = &tests.items[ti];
            work_items[wi].opt = opt_levels[oi];
            wi++;
        }
    }

    double t0 = now_monotonic();
    printf("=== C17 Conformance Runner: %zu tests x %zu opt (%zu runs), "
           "compiler=%s, std=%s, target=%s, opt=%s, verify_pir=%s, jobs=%d ===\n",
           tests.len, n_opts, n_work, cfg.compiler, cfg.std, cfg.target, opt_arg,
           cfg.verify_pir ? "True" : "False", jobs);
    fflush(stdout);

    if (n_work > 0) {
        int nthreads = jobs;
        if ((size_t)nthreads > n_work) nthreads = (int)n_work;
        PoolState ps;
        ps.cfg = &cfg;
        ps.items = work_items;
        ps.n_items = n_work;
        ps.results = results;
        ps.next_idx = 0;
        pthread_mutex_init(&ps.mu, NULL);

        pthread_t *ths = (pthread_t *)calloc((size_t)nthreads, sizeof(pthread_t));
        if (!ths) exit(2);
        for (int t = 0; t < nthreads; t++) {
            if (pthread_create(&ths[t], NULL, worker_main, &ps) != 0) {
                perror("pthread_create");
                exit(2);
            }
        }
        for (int t = 0; t < nthreads; t++) {
            pthread_join(ths[t], NULL);
        }
        free(ths);
        pthread_mutex_destroy(&ps.mu);
    }

    if (n_work > 1) {
        qsort(results, n_work, sizeof(TestResult), cmp_result);
    }

    int cls_pass[256] = {0};
    int cls_total[256] = {0};
    int cls_na[256] = {0};
    GroupCount *by_sec = NULL;
    size_t by_sec_len = 0, by_sec_cap = 0;
    GroupCount *by_phase = NULL;
    size_t by_phase_len = 0, by_phase_cap = 0;

    for (size_t i = 0; i < n_work; i++) {
        bool is_na = (strcmp(results[i].status, "NA") == 0);
        bool is_pass = (strcmp(results[i].status, "PASS") == 0) || is_na;
        unsigned char c = (unsigned char)results[i].cls;
        cls_total[c]++;
        if (is_pass) cls_pass[c]++;
        if (is_na) cls_na[c]++;
        group_add(&by_sec, &by_sec_len, &by_sec_cap, results[i].cls, results[i].section, is_pass);
        if (!is_pass) {
            group_add(&by_phase, &by_phase_len, &by_phase_cap, results[i].cls, results[i].phase, false);
        }
    }

    printf("\n=== SUMMARY BY CLASS ===\n");
    int tot_pass = 0;
    int tot_all = 0;
    for (size_t ci = 0; ci < n_classes; ci++) {
        unsigned char c = (unsigned char)classes[ci];
        if (cls_total[c] == 0) continue;
        double pct = 100.0 * (double)cls_pass[c] / (double)cls_total[c];
        if (cls_na[c] > 0) {
            printf("  Class %c: %4d / %4d (%5.1f%%) [N/A=%d]\n", toupper(c), cls_pass[c], cls_total[c], pct, cls_na[c]);
        } else {
            printf("  Class %c: %4d / %4d (%5.1f%%)\n", toupper(c), cls_pass[c], cls_total[c], pct);
        }
        tot_pass += cls_pass[c];
        tot_all += cls_total[c];
    }
    if (tot_all > 0) {
        printf("  TOTAL  : %4d / %4d (%5.1f%%) in %.1fs\n",
               tot_pass, tot_all, 100.0 * (double)tot_pass / (double)tot_all,
               now_monotonic() - t0);
    }

    if (by_phase_len > 0) {
        qsort(by_phase, by_phase_len, sizeof(GroupCount), cmp_group_desc);
        printf("\n=== FAILURE BREAKDOWN BY (CLASS, PHASE) ===\n");
        for (size_t i = 0; i < by_phase_len; i++) {
            printf("  Class %c / %-18s: %4d\n",
                   toupper((unsigned char)by_phase[i].cls), by_phase[i].key, by_phase[i].total);
        }
    }

    if (by_sec_len > 1) {
        qsort(by_sec, by_sec_len, sizeof(GroupCount), cmp_group_key);
    }
    printf("\n=== PASS RATE BY (CLASS, ISO C SECTION) ===\n");
    for (size_t i = 0; i < by_sec_len; i++) {
        double pct = 100.0 * (double)by_sec[i].pass / (double)by_sec[i].total;
        printf("  %c \xc2\xa7%-5s: %4d / %4d (%5.1f%%)\n",
               toupper((unsigned char)by_sec[i].cls), by_sec[i].key,
               by_sec[i].pass, by_sec[i].total, pct);
    }

    if (json_out[0]) {
        FILE *jf = fopen(json_out, "wb");
        if (!jf) {
            perror("fopen json");
        } else {
            fputs("{\n  \"compiler\": ", jf);
            json_write_str(jf, cfg.compiler);
            fputs(",\n  \"std\": ", jf);
            json_write_str(jf, cfg.std);
            fputs(",\n  \"target\": ", jf);
            json_write_str(jf, cfg.target);
            fputs(",\n  \"opt_levels\": [", jf);
            for (size_t oi = 0; oi < n_opts; oi++) {
                if (oi > 0) fputs(", ", jf);
                json_write_str(jf, opt_levels[oi]);
            }
            fprintf(jf, "],\n  \"verify_pir\": %s,\n  \"total\": %d,\n  \"passed\": %d,\n  \"results\": [\n",
                    cfg.verify_pir ? "true" : "false", tot_all, tot_pass);
            for (size_t i = 0; i < n_work; i++) {
                char cls_s[2] = {results[i].cls, '\0'};
                fputs("    {\"id\": ", jf);
                json_write_str(jf, results[i].id);
                fputs(", \"class\": ", jf);
                json_write_str(jf, cls_s);
                fputs(", \"section\": ", jf);
                json_write_str(jf, results[i].section);
                fputs(", \"opt\": ", jf);
                json_write_str(jf, results[i].opt);
                fputs(", \"status\": ", jf);
                json_write_str(jf, results[i].status);
                fputs(", \"phase\": ", jf);
                json_write_str(jf, results[i].phase);
                fputs(", \"detail\": ", jf);
                json_write_str(jf, results[i].detail);
                fprintf(jf, "}%s\n", (i + 1 < n_work) ? "," : "");
            }
            fputs("  ]\n}\n", jf);
            fclose(jf);
            printf("\nWrote detailed results to %s\n", json_out);
        }
    }

    free(by_sec);
    free(by_phase);
    free(work_items);
    free(results);
    for (size_t i = 0; i < tests.len; i++) {
        sv_free(&tests.items[i].files);
        directives_free(&tests.items[i].directives);
    }
    free(tests.items);

    return (tot_pass == tot_all) ? 0 : 1;
}
