/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * ACVC 1.11 (Ada 83 Compiler Validation Capability) parallel test runner
 * for ada-pir + pirc.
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

/* ============================================================================
 * Utilities: dynamic string vectors, paths, file IO, process runner
 * ============================================================================ */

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
    char *c = strdup(s);
    if (!c) {
        perror("strdup");
        exit(2);
    }
    v->items[v->len++] = c;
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
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static const char *path_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int cmp_basename_ci(const void *a, const void *b) {
    const char *sa = path_basename(*(const char *const *)a);
    const char *sb = path_basename(*(const char *const *)b);
    while (*sa && *sb) {
        int ca = tolower((unsigned char)*sa++);
        int cb = tolower((unsigned char)*sb++);
        if (ca != cb) return ca - cb;
    }
    return tolower((unsigned char)*sa) - tolower((unsigned char)*sb);
}

static int strcasecmp_local(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a++);
        int cb = tolower((unsigned char)*b++);
        if (ca != cb) return ca - cb;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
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

static bool file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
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
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char child[PATH_MAX];
            path_fmt(child, sizeof(child), "%s/%s", path, de->d_name);
            remove_tree(child);
        }
        closedir(d);
    }
    (void)rmdir(path);
}

static bool copy_file_bytes(const char *src, const char *dst) {
    int fi = open(src, O_RDONLY);
    if (fi < 0) return false;
    int fo = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fo < 0) {
        close(fi);
        return false;
    }
    char buf[16384];
    for (;;) {
        ssize_t n = read(fi, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fi);
            close(fo);
            return false;
        }
        if (n == 0) break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(fo, buf + off, (size_t)(n - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                close(fi);
                close(fo);
                return false;
            }
            off += w;
        }
    }
    close(fi);
    close(fo);
    return true;
}

static bool copy_tree(const char *src, const char *dst) {
    if (mkdir(dst, 0755) != 0 && errno != EEXIST) {
        return false;
    }
    DIR *d = opendir(src);
    if (!d) return false;
    struct dirent *de;
    bool ok = true;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char sp[PATH_MAX], dp[PATH_MAX];
        path_fmt(sp, sizeof(sp), "%s/%s", src, de->d_name);
        path_fmt(dp, sizeof(dp), "%s/%s", dst, de->d_name);
        struct stat st;
        if (stat(sp, &st) != 0) {
            ok = false;
            break;
        }
        if (S_ISDIR(st.st_mode)) {
            if (!copy_tree(sp, dp)) {
                ok = false;
                break;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (!copy_file_bytes(sp, dp)) {
                ok = false;
                break;
            }
        }
    }
    closedir(d);
    return ok;
}

static bool copy_lib_image(const char *src_lib, const char *dst) {
    static const char *const files[4] = {"PARSE.VM", "PARSE.BIN", "DIANA.BIN", "ADA__LIB.CTL"};
    for (int i = 0; i < 4; i++) {
        char sp[PATH_MAX], dp[PATH_MAX];
        snprintf(sp, sizeof(sp), "%s/%s", src_lib, files[i]);
        snprintf(dp, sizeof(dp), "%s/%s", dst, files[i]);
        if (!copy_file_bytes(sp, dp)) return false;
    }
    char sp[PATH_MAX], dp[PATH_MAX];
    snprintf(sp, sizeof(sp), "%s/ADA__LIB", src_lib);
    snprintf(dp, sizeof(dp), "%s/ADA__LIB", dst);
    return copy_tree(sp, dp);
}

static bool write_all_bytes(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = (len == 0) || (fwrite(data, 1, len, f) == len);
    fclose(f);
    return ok;
}

static char *read_file_bytes(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (out_len) *out_len = 0;
        return strdup("");
    }
    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) exit(2);
    for (;;) {
        if (len + 1 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) exit(2);
            buf = nb;
        }
        size_t got = fread(buf + len, 1, cap - 1 - len, f);
        len += got;
        if (got == 0) break;
    }
    fclose(f);
    buf[len] = '\0';
    if (out_len) *out_len = len;
    return buf;
}

static char *read_file_text(const char *path, size_t *out_len) {
    size_t len = 0;
    char *buf = read_file_bytes(path, &len);
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\0') buf[i] = ' ';
    }
    if (out_len) *out_len = len;
    return buf;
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
        if (mkdir(out, 0700) == 0) return true;
        if (errno != EEXIST) return false;
    }
    return false;
}

typedef struct {
    int rc;
    char *out;
    char *err;
} CmdResult;

static CmdResult run_cmd(char *const argv[], const char *cwd, double timeout_s, unsigned long *seq) {
    CmdResult res;
    res.rc = -1;
    res.out = NULL;
    res.err = NULL;

    unsigned long id = (*seq)++;
    char out_file[PATH_MAX], err_file[PATH_MAX];
    snprintf(out_file, sizeof(out_file), "%s/.cmd_out_%lu.tmp", cwd, id);
    snprintf(err_file, sizeof(err_file), "%s/.cmd_err_%lu.tmp", cwd, id);
    (void)unlink(out_file);
    (void)unlink(err_file);

    pid_t pid = fork();
    if (pid < 0) {
        res.out = strdup("");
        res.err = strdup("fork failed");
        return res;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        if (chdir(cwd) != 0) _exit(126);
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
        if (w == pid) break;
        if (w < 0 && errno != EINTR) break;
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
        res.out = read_file_text(out_file, NULL);
        res.err = read_file_text(err_file, NULL);
    }

    (void)unlink(out_file);
    (void)unlink(err_file);
    return res;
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
    return run_cmd(v->items, cwd, timeout_s, seq);
}

static void cmd_result_free(CmdResult *r) {
    free(r->out);
    free(r->err);
    r->out = NULL;
    r->err = NULL;
}

static char *str_to_upper_dup(const char *s, size_t len) {
    char *u = (char *)malloc(len + 1);
    if (!u) exit(2);
    for (size_t i = 0; i < len; i++) {
        u[i] = s[i] == '\0' ? ' ' : (char)toupper((unsigned char)s[i]);
    }
    u[len] = '\0';
    return u;
}

static void trim_copy(const char *s, char *out, size_t max_chars, size_t out_sz) {
    if (!s) {
        out[0] = '\0';
        return;
    }
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
    if (len > max_chars) len = max_chars;
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, s, len);
    out[len] = '\0';
}

/* ============================================================================
 * ACVC 1.11 Macro Table & Preprocessor
 * ============================================================================ */

typedef struct {
    char *key;
    char *val;
} MacroEntry;

typedef struct {
    MacroEntry *items;
    size_t len;
    size_t cap;
} MacroTable;

static void mt_init(MacroTable *t) {
    t->items = NULL;
    t->len = 0;
    t->cap = 0;
}

static void mt_set(MacroTable *t, const char *key, const char *val) {
    for (size_t i = 0; i < t->len; i++) {
        if (strcmp(t->items[i].key, key) == 0) {
            free(t->items[i].val);
            t->items[i].val = strdup(val);
            if (!t->items[i].val) exit(2);
            return;
        }
    }
    if (t->len == t->cap) {
        size_t ncap = t->cap ? t->cap * 2 : 128;
        MacroEntry *ni = (MacroEntry *)realloc(t->items, ncap * sizeof(MacroEntry));
        if (!ni) exit(2);
        t->items = ni;
        t->cap = ncap;
    }
    t->items[t->len].key = strdup(key);
    t->items[t->len].val = strdup(val);
    if (!t->items[t->len].key || !t->items[t->len].val) exit(2);
    t->len++;
}

static const char *mt_get(const MacroTable *t, const char *key) {
    for (size_t i = 0; i < t->len; i++) {
        if (strcmp(t->items[i].key, key) == 0) return t->items[i].val;
    }
    return NULL;
}

static void mt_clone(const MacroTable *src, MacroTable *dst) {
    mt_init(dst);
    for (size_t i = 0; i < src->len; i++) {
        mt_set(dst, src->items[i].key, src->items[i].val);
    }
}

static void mt_free(MacroTable *t) {
    for (size_t i = 0; i < t->len; i++) {
        free(t->items[i].key);
        free(t->items[i].val);
    }
    free(t->items);
    t->items = NULL;
    t->len = 0;
    t->cap = 0;
}

static char *repeat_char(char c, int count) {
    if (count < 0) count = 0;
    char *s = (char *)malloc((size_t)count + 1);
    if (!s) exit(2);
    memset(s, (unsigned char)c, (size_t)count);
    s[count] = '\0';
    return s;
}

static void build_macros(MacroTable *t, int max_in_len) {
    mt_init(t);
    if (max_in_len < 20) max_in_len = 20;
    int half = max_in_len / 2;

    char numbuf[32];
    snprintf(numbuf, sizeof(numbuf), "%d", max_in_len);
    mt_set(t, "MAX_IN_LEN", numbuf);

    char *big_id1 = (char *)malloc((size_t)max_in_len + 1);
    char *big_id2 = (char *)malloc((size_t)max_in_len + 1);
    char *big_id3 = (char *)malloc((size_t)max_in_len + 1);
    char *big_id4 = (char *)malloc((size_t)max_in_len + 1);
    if (!big_id1 || !big_id2 || !big_id3 || !big_id4) exit(2);

    memset(big_id1, 'A', (size_t)(max_in_len - 1));
    big_id1[max_in_len - 1] = '1';
    big_id1[max_in_len] = '\0';

    memset(big_id2, 'A', (size_t)(max_in_len - 1));
    big_id2[max_in_len - 1] = '2';
    big_id2[max_in_len] = '\0';

    memset(big_id3, 'A', (size_t)max_in_len);
    big_id3[half - 1] = '3';
    big_id3[max_in_len] = '\0';

    memset(big_id4, 'A', (size_t)max_in_len);
    big_id4[half - 1] = '4';
    big_id4[max_in_len] = '\0';

    char *big_str1 = (char *)malloc((size_t)half + 3);
    char *big_str2 = (char *)malloc((size_t)(max_in_len - half) + 3);
    char *max_str_lit = (char *)malloc((size_t)max_in_len + 1);
    char *big_int_lit = (char *)malloc((size_t)max_in_len + 1);
    char *big_real_lit = (char *)malloc((size_t)max_in_len + 1);
    char *max_len_int_based = (char *)malloc((size_t)max_in_len + 1);
    char *max_len_real_based = (char *)malloc((size_t)max_in_len + 1);
    if (!big_str1 || !big_str2 || !max_str_lit || !big_int_lit || !big_real_lit ||
        !max_len_int_based || !max_len_real_based) exit(2);

    big_str1[0] = '"';
    memcpy(big_str1 + 1, big_id1, (size_t)half);
    big_str1[half + 1] = '"';
    big_str1[half + 2] = '\0';

    int rem = max_in_len - half;
    big_str2[0] = '"';
    memcpy(big_str2 + 1, big_id1 + half, (size_t)rem);
    big_str2[rem + 1] = '"';
    big_str2[rem + 2] = '\0';

    max_str_lit[0] = '"';
    memset(max_str_lit + 1, 'A', (size_t)(max_in_len - 2));
    max_str_lit[max_in_len - 1] = '"';
    max_str_lit[max_in_len] = '\0';

    memset(big_int_lit, '0', (size_t)(max_in_len - 3));
    memcpy(big_int_lit + max_in_len - 3, "298", 4);

    memset(big_real_lit, '0', (size_t)(max_in_len - 5));
    memcpy(big_real_lit + max_in_len - 5, "690.0", 6);

    memcpy(max_len_int_based, "2:", 2);
    memset(max_len_int_based + 2, '0', (size_t)(max_in_len - 5));
    memcpy(max_len_int_based + max_in_len - 3, "11:", 4);

    memcpy(max_len_real_based, "16:", 3);
    memset(max_len_real_based + 3, '0', (size_t)(max_in_len - 7));
    memcpy(max_len_real_based + max_in_len - 4, "F.E:", 5);

    int nblanks = max_in_len - 20;
    if (nblanks < 1) nblanks = 1;
    char *blanks = repeat_char(' ', nblanks);

    mt_set(t, "BIG_ID1", big_id1);
    mt_set(t, "BIG_ID2", big_id2);
    mt_set(t, "BIG_ID3", big_id3);
    mt_set(t, "BIG_ID4", big_id4);
    mt_set(t, "BIG_STRING1", big_str1);
    mt_set(t, "BIG_STRING2", big_str2);
    mt_set(t, "MAX_STRING_LITERAL", max_str_lit);
    mt_set(t, "BIG_INT_LIT", big_int_lit);
    mt_set(t, "BIG_REAL_LIT", big_real_lit);
    mt_set(t, "MAX_LEN_INT_BASED_LITERAL", max_len_int_based);
    mt_set(t, "MAX_LEN_REAL_BASED_LITERAL", max_len_real_based);
    mt_set(t, "BLANKS", blanks);

    free(big_id1);
    free(big_id2);
    free(big_id3);
    free(big_id4);
    free(big_str1);
    free(big_str2);
    free(max_str_lit);
    free(big_int_lit);
    free(big_real_lit);
    free(max_len_int_based);
    free(max_len_real_based);
    free(blanks);

    mt_set(t, "ACC_SIZE", "64");
    mt_set(t, "ALIGNMENT", "8");
    mt_set(t, "COUNT_LAST", "2147483647");
    mt_set(t, "DEFAULT_MEM_SIZE", "9223372036854775807");
    mt_set(t, "DEFAULT_STOR_UNIT", "8");
    mt_set(t, "DEFAULT_SYS_NAME", "PIR_TARGET");
    mt_set(t, "DELTA_DOC", "2.0**(-63)");
    mt_set(t, "ENTRY_ADDRESS", "16#0040#");
    mt_set(t, "ENTRY_ADDRESS1", "16#0080#");
    mt_set(t, "ENTRY_ADDRESS2", "16#0100#");
    mt_set(t, "FIELD_LAST", "2147483647");
    mt_set(t, "FILE_TERMINATOR", "' '");
    mt_set(t, "FIXED_NAME", "NO_SUCH_FIXED_TYPE");
    mt_set(t, "FLOAT_NAME", "NO_SUCH_FLOAT_TYPE");
    mt_set(t, "FORM_STRING", "\"\"");
    mt_set(t, "FORM_STRING2", "\"CANNOT_RESTRICT_FILE_CAPACITY\"");
    mt_set(t, "GREATER_THAN_DURATION", "100_000.0");
    mt_set(t, "GREATER_THAN_DURATION_BASE_LAST", "2_000_000_000.0");
    mt_set(t, "GREATER_THAN_FLOAT_BASE_LAST", "1.0E+39");
    mt_set(t, "GREATER_THAN_FLOAT_SAFE_LARGE", "1.0E+38");
    mt_set(t, "GREATER_THAN_SHORT_FLOAT_SAFE_LARGE", "1.0E+38");
    mt_set(t, "HIGH_PRIORITY", "10");
    mt_set(t, "ILLEGAL_EXTERNAL_FILE_NAME1", "/nonexistent_acvc_dir_1/file");
    mt_set(t, "ILLEGAL_EXTERNAL_FILE_NAME2", "/nonexistent_acvc_dir_2/file");
    mt_set(t, "INAPPROPRIATE_LINE_LENGTH", "-1");
    mt_set(t, "INAPPROPRIATE_PAGE_LENGTH", "-1");
    mt_set(t, "INCLUDE_PRAGMA1", "PRAGMA INCLUDE (\"A28006D1.TST\")");
    mt_set(t, "INCLUDE_PRAGMA2", "PRAGMA INCLUDE (\"B28006F1.TST\")");
    mt_set(t, "INTEGER_FIRST", "-2147483648");
    mt_set(t, "INTEGER_LAST", "2147483647");
    mt_set(t, "INTEGER_LAST_PLUS_1", "2147483648");
    mt_set(t, "INTERFACE_LANGUAGE", "NO_LANGUAGE");
    mt_set(t, "LESS_THAN_DURATION", "-100_000.0");
    mt_set(t, "LESS_THAN_DURATION_BASE_FIRST", "-2_000_000_000.0");
    mt_set(t, "LINE_TERMINATOR", "ASCII.LF");
    mt_set(t, "LOW_PRIORITY", "0");
    mt_set(t, "MACHINE_CODE_STATEMENT", "NULL;");
    mt_set(t, "MACHINE_CODE_TYPE", "NO_SUCH_TYPE");
    mt_set(t, "MANTISSA_DOC", "63");
    mt_set(t, "MAX_DIGITS", "15");
    mt_set(t, "MAX_INT", "9223372036854775807");
    mt_set(t, "MAX_INT_PLUS_1", "9223372036854775808");
    mt_set(t, "MIN_INT", "-9223372036854775808");
    mt_set(t, "NAME", "NO_SUCH_TYPE_AVAILABLE");
    mt_set(t, "NAME_LIST", "PIR_TARGET");
    mt_set(t, "NAME_SPECIFICATION1", "X2120A");
    mt_set(t, "NAME_SPECIFICATION2", "X2120B");
    mt_set(t, "NAME_SPECIFICATION3", "X3119A");
    mt_set(t, "NEG_BASED_INT", "16#F000_0000_0000_000E#");
    mt_set(t, "NEW_MEM_SIZE", "9223372036854775807");
    mt_set(t, "NEW_STOR_UNIT", "8");
    mt_set(t, "NEW_SYS_NAME", "PIR_TARGET");
    mt_set(t, "PAGE_TERMINATOR", "ASCII.FF");
    mt_set(t, "RECORD_DEFINITION", "NEW INTEGER;");
    mt_set(t, "RECORD_NAME", "NO_SUCH_MACHINE_CODE_TYPE");
    mt_set(t, "TASK_SIZE", "64");
    mt_set(t, "TASK_STORAGE_SIZE", "65536");
    mt_set(t, "TICK", "1.0E-9");
    mt_set(t, "VARIABLE_ADDRESS", "FCNDECL.VAR_BUF_0'ADDRESS");
    mt_set(t, "VARIABLE_ADDRESS1", "FCNDECL.VAR_BUF_1'ADDRESS");
    mt_set(t, "VARIABLE_ADDRESS2", "FCNDECL.VAR_BUF_2'ADDRESS");
    mt_set(t, "YOUR_PRAGMA", "NO_SUCH_PRAGMA");
}

static bool has_ext_ci(const char *path, const char *ext) {
    size_t plen = strlen(path);
    size_t elen = strlen(ext);
    if (plen < elen) return false;
    return strcasecmp_local(path + plen - elen, ext) == 0;
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb) {
    sb->cap = 1024;
    sb->len = 0;
    sb->data = (char *)malloc(sb->cap);
    if (!sb->data) exit(2);
    sb->data[0] = '\0';
}

static void sb_append(StrBuf *sb, const char *s, size_t n) {
    if (sb->len + n + 1 > sb->cap) {
        while (sb->len + n + 1 > sb->cap) sb->cap *= 2;
        char *nd = (char *)realloc(sb->data, sb->cap);
        if (!nd) exit(2);
        sb->data = nd;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_push(StrBuf *sb, char c) {
    if (sb->len + 2 > sb->cap) {
        sb->cap *= 2;
        char *nd = (char *)realloc(sb->data, sb->cap);
        if (!nd) exit(2);
        sb->data = nd;
    }
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

static char *preprocess_source(const char *path, const MacroTable *macros, size_t *out_len) {
    size_t raw_len = 0;
    char *raw = read_file_bytes(path, &raw_len);
    bool is_tst = has_ext_ci(path, ".tst");

    StrBuf sb;
    sb_init(&sb);

    size_t i = 0;
    while (i < raw_len) {
        if (raw[i] == '\r') {
            sb_push(&sb, '\n');
            if (i + 1 < raw_len && raw[i + 1] == '\n') i += 2;
            else i++;
            continue;
        }
        if (is_tst && raw[i] == '$' && i + 1 < raw_len &&
            (isupper((unsigned char)raw[i + 1]) || isdigit((unsigned char)raw[i + 1]) || raw[i + 1] == '_')) {
            size_t start = i + 1;
            size_t j = start;
            while (j < raw_len &&
                   (isupper((unsigned char)raw[j]) || isdigit((unsigned char)raw[j]) || raw[j] == '_')) {
                j++;
            }
            size_t klen = j - start;
            char key[128];
            if (klen < sizeof(key)) {
                memcpy(key, raw + start, klen);
                key[klen] = '\0';
                const char *val = mt_get(macros, key);
                if (val) {
                    sb_append(&sb, val, strlen(val));
                    i = j;
                    continue;
                }
            }
        }
        sb_push(&sb, raw[i++]);
    }
    free(raw);
    if (out_len) *out_len = sb.len;
    return sb.data;
}

/* ============================================================================
 * Withdrawn Tests & Discovery
 * ============================================================================ */

static void load_withdrawn_tests(const char *acvc_dir, StrVec *out) {
    char wpath[PATH_MAX];
    snprintf(wpath, sizeof(wpath), "%s/wdrwn83.txt", acvc_dir);
    if (!file_exists(wpath)) return;

    FILE *f = fopen(wpath, "rb");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (strlen(p) >= 8 && p[7] == ':') {
            char c0 = (char)toupper((unsigned char)p[0]);
            char c1 = (char)toupper((unsigned char)p[1]);
            bool ok = (c0 == 'A' || c0 == 'B' || c0 == 'C' || c0 == 'D' || c0 == 'E' || c0 == 'L') &&
                      ((c1 >= '0' && c1 <= '9') || (c1 >= 'A' && c1 <= 'E'));
            for (int k = 2; ok && k < 7; k++) {
                char ck = (char)toupper((unsigned char)p[k]);
                if (!((ck >= '0' && ck <= '9') || (ck >= 'A' && ck <= 'Z'))) ok = false;
            }
            if (ok) {
                char tid[8];
                for (int k = 0; k < 7; k++) tid[k] = (char)tolower((unsigned char)p[k]);
                tid[7] = '\0';
                sv_push_dup(out, tid);
            }
        }
    }
    fclose(f);
    if (out->len > 1) {
        qsort(out->items, out->len, sizeof(char *), cmp_cstr_ptr);
    }
}

static bool sv_contains_sorted(const StrVec *v, const char *key) {
    if (v->len == 0) return false;
    return bsearch(&key, v->items, v->len, sizeof(char *), cmp_cstr_ptr) != NULL;
}

typedef struct {
    char id[16];
    char cls;
    char chap;
    StrVec files;
} AcvcTest;

typedef struct {
    AcvcTest *items;
    size_t len;
    size_t cap;
} AcvcTestVec;

static void atv_push(AcvcTestVec *v, const AcvcTest *t) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 256;
        AcvcTest *ni = (AcvcTest *)realloc(v->items, ncap * sizeof(AcvcTest));
        if (!ni) exit(2);
        v->items = ni;
        v->cap = ncap;
    }
    v->items[v->len++] = *t;
}

static int cmp_acvc_test(const void *a, const void *b) {
    return strcmp(((const AcvcTest *)a)->id, ((const AcvcTest *)b)->id);
}

static const char *class_dir_name(char cls) {
    switch (cls) {
        case 'a': return "atests";
        case 'b': return "btests";
        case 'c': return "ctests";
        case 'd': return "dtests";
        case 'e': return "etests";
        case 'l': return "ltests";
        default: return "";
    }
}

typedef struct {
    char id[16];
    char *path;
} RawFile;

typedef struct {
    RawFile *items;
    size_t len;
    size_t cap;
} RawFileVec;

static void rfv_push(RawFileVec *v, const char *id, const char *path) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 1024;
        RawFile *ni = (RawFile *)realloc(v->items, ncap * sizeof(RawFile));
        if (!ni) exit(2);
        v->items = ni;
        v->cap = ncap;
    }
    snprintf(v->items[v->len].id, sizeof(v->items[v->len].id), "%s", id);
    v->items[v->len].path = strdup(path);
    if (!v->items[v->len].path) exit(2);
    v->len++;
}

static int cmp_rawfile(const void *a, const void *b) {
    const RawFile *ra = (const RawFile *)a;
    const RawFile *rb = (const RawFile *)b;
    int c = strcmp(ra->id, rb->id);
    if (c != 0) return c;
    return strcasecmp_local(path_basename(ra->path), path_basename(rb->path));
}

static void walk_acvc_dir(const char *dir, RawFileVec *out) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char full[PATH_MAX];
        path_fmt(full, sizeof(full), "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            walk_acvc_dir(full, out);
        } else if (S_ISREG(st.st_mode)) {
            if (has_ext_ci(de->d_name, ".ada") || has_ext_ci(de->d_name, ".dep") || has_ext_ci(de->d_name, ".tst")) {
                const char *dot = strrchr(de->d_name, '.');
                size_t slen = dot ? (size_t)(dot - de->d_name) : strlen(de->d_name);
                if (slen > 7) slen = 7;
                char tid[16];
                for (size_t k = 0; k < slen; k++) {
                    tid[k] = (char)tolower((unsigned char)de->d_name[k]);
                }
                tid[slen] = '\0';
                rfv_push(out, tid, full);
            }
        }
    }
    closedir(d);
}

static int discover_tests(
    const char *acvc_dir,
    const char *classes,
    size_t n_classes,
    const bool chapters_mask[256],
    bool has_chapters,
    const regex_t *flt_re,
    bool has_flt,
    bool include_withdrawn,
    AcvcTestVec *out
) {
    StrVec withdrawn;
    sv_init(&withdrawn);
    if (!include_withdrawn) {
        load_withdrawn_tests(acvc_dir, &withdrawn);
    }

    RawFileVec rfv = {NULL, 0, 0};
    for (size_t ci = 0; ci < n_classes; ci++) {
        char cdir[PATH_MAX];
        snprintf(cdir, sizeof(cdir), "%s/%s", acvc_dir, class_dir_name(classes[ci]));
        if (dir_exists(cdir)) {
            walk_acvc_dir(cdir, &rfv);
        }
    }

    if (rfv.len > 1) {
        qsort(rfv.items, rfv.len, sizeof(RawFile), cmp_rawfile);
    }

    int withdrawn_skipped = 0;
    size_t i = 0;
    while (i < rfv.len) {
        size_t j = i + 1;
        while (j < rfv.len && strcmp(rfv.items[j].id, rfv.items[i].id) == 0) j++;

        const char *tid = rfv.items[i].id;
        char cls = tid[0];
        char chap = tid[1] ? tid[1] : '\0';

        bool skip = false;
        if (has_chapters && !chapters_mask[(unsigned char)chap]) skip = true;
        if (!skip && has_flt && regexec(flt_re, tid, 0, NULL, 0) != 0) skip = true;
        if (!skip && sv_contains_sorted(&withdrawn, tid)) {
            withdrawn_skipped++;
            skip = true;
        }

        if (!skip) {
            AcvcTest tc;
            memset(&tc, 0, sizeof(tc));
            snprintf(tc.id, sizeof(tc.id), "%s", tid);
            tc.cls = cls;
            tc.chap = chap;
            sv_init(&tc.files);
            for (size_t k = i; k < j; k++) {
                if (strcmp(tid, "a28006d") == 0 &&
                    strcasecmp_local(path_basename(rfv.items[k].path), "a28006d1.tst") == 0) {
                    continue;
                }
                sv_push_dup(&tc.files, rfv.items[k].path);
            }
            if (tc.files.len > 1) {
                qsort(tc.files.items, tc.files.len, sizeof(char *), cmp_basename_ci);
            }
            atv_push(out, &tc);
        }
        i = j;
    }

    for (size_t k = 0; k < rfv.len; k++) free(rfv.items[k].path);
    free(rfv.items);
    sv_free(&withdrawn);

    if (out->len > 1) {
        qsort(out->items, out->len, sizeof(AcvcTest), cmp_acvc_test);
    }
    return withdrawn_skipped;
}

/* ============================================================================
 * N/A Compile Rejection & DIANA Pipeline
 * ============================================================================ */

static bool is_na_compile_rejection(const char *src, size_t src_len, const char *errphase_out, const char *extra_out) {
    size_t elen = errphase_out ? strlen(errphase_out) : 0;
    size_t xlen = extra_out ? strlen(extra_out) : 0;
    char *combined = (char *)malloc(elen + xlen + 2);
    if (!combined) exit(2);
    if (elen) memcpy(combined, errphase_out, elen);
    combined[elen] = '\n';
    if (xlen) memcpy(combined + elen + 1, extra_out, xlen);
    combined[elen + 1 + xlen] = '\0';

    if (strstr(combined, "NO_SUCH_TYPE_AVAILABLE") ||
        strstr(combined, "NO_SUCH_TYPE") ||
        strstr(combined, "NO_SUCH_FLOAT_TYPE") ||
        strstr(combined, "NO_SUCH_FIXED_TYPE") ||
        strstr(combined, "Unsupported interface language") ||
        strstr(combined, "generic subunit body must be in same file as spec")) {
        free(combined);
        return true;
    }

    char *src_up = str_to_upper_dup(src, src_len);
    bool combined_nonempty = false;
    for (const char *p = combined; *p; p++) {
        if (!isspace((unsigned char)*p)) {
            combined_nonempty = true;
            break;
        }
    }
    if (combined_nonempty && strstr(src_up, "GENERIC UNIT BODIES AND SUBUNIT BODIES BE IN THE SAME FILE")) {
        free(src_up);
        free(combined);
        return true;
    }

    /* Count source lines to allocate na_lines bitmap */
    size_t n_lines = 1;
    for (size_t i = 0; i < src_len; i++) {
        if (src_up[i] == '\n') n_lines++;
    }
    bool *na_lines = (bool *)calloc(n_lines + 8, sizeof(bool));
    if (!na_lines) exit(2);

    bool any_na = false;
    size_t line_no = 1;
    const char *p = src_up;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        char *lbuf = (char *)malloc(llen + 1);
        if (!lbuf) exit(2);
        memcpy(lbuf, p, llen);
        lbuf[llen] = '\0';

        if (strstr(lbuf, "N/A => ERROR") || strstr(lbuf, "NA => ERROR") || strstr(lbuf, "N/A=>ERROR")) {
            any_na = true;
            na_lines[line_no] = true;
            if (strstr(lbuf, "PRECEDING LINE") && line_no > 1) {
                na_lines[line_no - 1] = true;
            }
            if (strstr(lbuf, "PROCEDURE ") || strstr(lbuf, "PACKAGE ") || strstr(lbuf, "FUNCTION ")) {
                for (size_t off = 1; off <= 4 && line_no + off < n_lines + 8; off++) {
                    na_lines[line_no + off] = true;
                }
            }
        }
        free(lbuf);
        line_no++;
        if (!eol) break;
        p = eol + 1;
    }
    free(src_up);

    if (!any_na) {
        free(na_lines);
        free(combined);
        return false;
    }

    if (strstr(combined, "Line too long for implementation") ||
        strstr(combined, "Floating type too large for implementation")) {
        free(na_lines);
        free(combined);
        return true;
    }
    free(combined);

    bool matched = false;
    if (errphase_out) {
        size_t cur_line = 0;
        const char *ep = errphase_out;
        while (*ep) {
            const char *eol = strchr(ep, '\n');
            size_t llen = eol ? (size_t)(eol - ep) : strlen(ep);
            char *lbuf = (char *)malloc(llen + 1);
            if (!lbuf) exit(2);
            memcpy(lbuf, ep, llen);
            lbuf[llen] = '\0';

            const char *q = lbuf;
            while (*q && isspace((unsigned char)*q)) q++;
            if (isdigit((unsigned char)*q)) {
                char *endp = NULL;
                unsigned long val = strtoul(q, &endp, 10);
                if (endp && *endp == ':') {
                    cur_line = (size_t)val;
                }
            } else if (strstr(lbuf, "==>") && cur_line > 0) {
                if (cur_line < n_lines + 8 && na_lines[cur_line]) {
                    matched = true;
                }
            }
            free(lbuf);
            if (matched || !eol) break;
            ep = eol + 1;
        }
    }

    free(na_lines);
    return matched;
}

static bool is_warning_errphase_line(const char *line) {
    const char *arrow = strstr(line, "==>");
    if (!arrow) return false;
    const char *p = arrow + 3;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!isdigit((unsigned char)*p)) return false;
    while (isdigit((unsigned char)*p)) p++;
    if (*p != ':') return false;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    return strncmp(p, "(W)", 3) == 0;
}

typedef struct {
    char acvc_dir[PATH_MAX];
    char root_dir[PATH_MAX];
    char ada_front_dir[PATH_MAX];
    char diana_bin[PATH_MAX];
    char diana2pir[PATH_MAX];
    char ada83_bind[PATH_MAX];
    char rtl_img[PATH_MAX];
    char pirc[PATH_MAX];
    char target[128];
    char opt[16];
    double timeout_s;
    bool verbose;
} AcvcCfg;

static bool compile_unit_in_dir(
    const AcvcCfg *cfg,
    const char *work,
    const char *src_bytes,
    size_t src_len,
    const char *unit_tag,
    bool emit_main,
    bool checks,
    bool compile_obj,
    double timeout_s,
    bool allow_na_reject,
    const char *record_obj,
    unsigned long *seq,
    char *out_phase,
    size_t phase_sz,
    char *out_detail,
    size_t detail_sz,
    StrVec *out_objs
) {
    static const char *const tmps[5] = {"$$$.TMP", "$$$PGM.TMP", "SEMPHASE.TMP", "WRITELIB.TMP", "ADA__LIB.TMP"};
    for (int i = 0; i < 5; i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", work, tmps[i]);
        (void)unlink(p);
    }

    char pgm_p[PATH_MAX], vm_p[PATH_MAX], tmp_p[PATH_MAX], sem_p[PATH_MAX], wl_p[PATH_MAX];
    snprintf(pgm_p, sizeof(pgm_p), "%s/$$$PGM.TMP", work);
    snprintf(vm_p, sizeof(vm_p), "%s/PARSE.VM", work);
    snprintf(tmp_p, sizeof(tmp_p), "%s/$$$.TMP", work);
    snprintf(sem_p, sizeof(sem_p), "%s/SEMPHASE.TMP", work);
    snprintf(wl_p, sizeof(wl_p), "%s/WRITELIB.TMP", work);

    if (!write_all_bytes(pgm_p, src_bytes, src_len) || !copy_file_bytes(vm_p, tmp_p)) {
        snprintf(out_phase, phase_sz, "setup");
        snprintf(out_detail, detail_sz, "failed writing temp DIANA files");
        return false;
    }

    char bin_par[PATH_MAX], bin_err[PATH_MAX], bin_lib[PATH_MAX], bin_sem[PATH_MAX], bin_wl[PATH_MAX];
    path_fmt(bin_par, sizeof(bin_par), "%s/parphase", cfg->diana_bin);
    path_fmt(bin_err, sizeof(bin_err), "%s/errphase", cfg->diana_bin);
    path_fmt(bin_lib, sizeof(bin_lib), "%s/libphase", cfg->diana_bin);
    path_fmt(bin_sem, sizeof(bin_sem), "%s/semphase", cfg->diana_bin);
    path_fmt(bin_wl, sizeof(bin_wl), "%s/writelib", cfg->diana_bin);

    /* parphase */
    {
        char *argv_par[2] = {bin_par, NULL};
        CmdResult cr = run_cmd(argv_par, work, timeout_s, seq);
        if (cr.rc != 0 || strstr(cr.out, "Syntax error") || strstr(cr.err, "Syntax error") ||
            strstr(cr.out, "Line too long for implementation")) {
            char *argv_err[2] = {bin_err, NULL};
            CmdResult er = run_cmd(argv_err, work, timeout_s, seq);
            if (allow_na_reject && is_na_compile_rejection(src_bytes, src_len, er.out, cr.out)) {
                cmd_result_free(&er);
                cmd_result_free(&cr);
                snprintf(out_phase, phase_sz, "na_compile");
                snprintf(out_detail, detail_sz, "N/A => ERROR rejected in parphase");
                return false;
            }
            const char *msg = er.out[0] ? er.out : (cr.out[0] ? cr.out : cr.err);
            trim_copy(msg, out_detail, 300, detail_sz);
            cmd_result_free(&er);
            cmd_result_free(&cr);
            snprintf(out_phase, phase_sz, "parphase");
            return false;
        }
        cmd_result_free(&cr);
    }

    /* libphase */
    {
        char *argv_lib[2] = {bin_lib, NULL};
        CmdResult cr = run_cmd(argv_lib, work, timeout_s, seq);
        if (cr.rc != 0) {
            size_t lo = strlen(cr.out), le = strlen(cr.err);
            char *comb = (char *)malloc(lo + le + 1);
            if (!comb) exit(2);
            memcpy(comb, cr.out, lo);
            memcpy(comb + lo, cr.err, le + 1);
            trim_copy(comb, out_detail, 300, detail_sz);
            free(comb);
            cmd_result_free(&cr);
            snprintf(out_phase, phase_sz, "libphase");
            return false;
        }
        cmd_result_free(&cr);
    }

    /* semphase */
    (void)copy_file_bytes(tmp_p, sem_p);
    {
        char *argv_sem[2] = {bin_sem, NULL};
        CmdResult cr = run_cmd(argv_sem, work, timeout_s, seq);
        if (cr.rc != 0) {
            char *argv_err[2] = {bin_err, NULL};
            CmdResult er = run_cmd(argv_err, work, timeout_s, seq);
            if (allow_na_reject && is_na_compile_rejection(src_bytes, src_len, er.out, "")) {
                cmd_result_free(&er);
                cmd_result_free(&cr);
                snprintf(out_phase, phase_sz, "na_compile");
                snprintf(out_detail, detail_sz, "N/A => ERROR rejected in semphase");
                return false;
            }
            const char *msg = er.out[0] ? er.out : (cr.out[0] ? cr.out : cr.err);
            trim_copy(msg, out_detail, 300, detail_sz);
            cmd_result_free(&er);
            cmd_result_free(&cr);
            snprintf(out_phase, phase_sz, "semphase");
            return false;
        }
        cmd_result_free(&cr);
    }

    /* errphase check */
    {
        char *argv_err[2] = {bin_err, NULL};
        CmdResult er = run_cmd(argv_err, work, timeout_s, seq);
        StrVec err_lines;
        sv_init(&err_lines);
        const char *p = er.out;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t llen = eol ? (size_t)(eol - p) : strlen(p);
            char *lbuf = (char *)malloc(llen + 1);
            if (!lbuf) exit(2);
            memcpy(lbuf, p, llen);
            lbuf[llen] = '\0';
            if (strstr(lbuf, "==>") && !is_warning_errphase_line(lbuf)) {
                sv_push_dup(&err_lines, lbuf);
            }
            free(lbuf);
            if (!eol) break;
            p = eol + 1;
        }
        if (err_lines.len > 0) {
            if (allow_na_reject && is_na_compile_rejection(src_bytes, src_len, er.out, "")) {
                sv_free(&err_lines);
                cmd_result_free(&er);
                snprintf(out_phase, phase_sz, "na_compile");
                snprintf(out_detail, detail_sz, "N/A => ERROR rejected in semphase");
                return false;
            }
            StrBuf joined;
            sb_init(&joined);
            size_t limit = err_lines.len < 3 ? err_lines.len : 3;
            for (size_t k = 0; k < limit; k++) {
                if (k > 0) sb_append(&joined, "; ", 2);
                sb_append(&joined, err_lines.items[k], strlen(err_lines.items[k]));
            }
            trim_copy(joined.data, out_detail, 300, detail_sz);
            free(joined.data);
            sv_free(&err_lines);
            cmd_result_free(&er);
            snprintf(out_phase, phase_sz, "semphase");
            return false;
        }
        sv_free(&err_lines);
        cmd_result_free(&er);
    }

    /* diana2pir */
    char pir_path[PATH_MAX];
    snprintf(pir_path, sizeof(pir_path), "%s/%s.pir", work, unit_tag);
    {
        StrVec dcmd;
        sv_init(&dcmd);
        char argbuf[PATH_MAX + 64];
        sv_push_dup(&dcmd, cfg->diana2pir);
        snprintf(argbuf, sizeof(argbuf), "--target=%s", cfg->target);
        sv_push_dup(&dcmd, argbuf);
        sv_push_dup(&dcmd, checks ? "--checks" : "--no-checks");
        sv_push_dup(&dcmd, emit_main ? "--main" : "--no-main");
        sv_push_dup(&dcmd, "-o");
        sv_push_dup(&dcmd, pir_path);
        if (record_obj && record_obj[0]) {
            snprintf(argbuf, sizeof(argbuf), "--lib=%s/ADA__LIB", work);
            sv_push_dup(&dcmd, argbuf);
            snprintf(argbuf, sizeof(argbuf), "--record-obj=%s", record_obj);
            sv_push_dup(&dcmd, argbuf);
        }
        CmdResult cr = run_strvec(&dcmd, work, timeout_s, seq);
        sv_free(&dcmd);
        if (cr.rc != 0) {
            StrBuf comb;
            sb_init(&comb);
            char t1[1024], t2[1024];
            trim_copy(cr.out, t1, sizeof(t1) - 1, sizeof(t1));
            trim_copy(cr.err, t2, sizeof(t2) - 1, sizeof(t2));
            if (t1[0]) sb_append(&comb, t1, strlen(t1));
            if (t1[0] && t2[0]) sb_push(&comb, '\n');
            if (t2[0]) sb_append(&comb, t2, strlen(t2));
            if (allow_na_reject && is_na_compile_rejection(src_bytes, src_len, "", comb.data)) {
                free(comb.data);
                cmd_result_free(&cr);
                snprintf(out_phase, phase_sz, "na_compile");
                snprintf(out_detail, detail_sz, "N/A => ERROR rejected in diana2pir");
                return false;
            }
            trim_copy(comb.data, out_detail, 400, detail_sz);
            free(comb.data);
            cmd_result_free(&cr);
            snprintf(out_phase, phase_sz, "diana2pir");
            return false;
        }
        cmd_result_free(&cr);
    }

    /* Save compiled unit to ADA__LIB */
    {
        char lib_tmp[PATH_MAX], lib_ctl[PATH_MAX];
        snprintf(lib_tmp, sizeof(lib_tmp), "%s/ADA__LIB.TMP", work);
        snprintf(lib_ctl, sizeof(lib_ctl), "%s/ADA__LIB.CTL", work);
        if (file_exists(lib_tmp)) {
            (void)rename(lib_tmp, lib_ctl);
        }
        (void)copy_file_bytes(tmp_p, wl_p);
        char *argv_wl[2] = {bin_wl, NULL};
        CmdResult cr = run_cmd(argv_wl, work, timeout_s, seq);
        cmd_result_free(&cr);
    }

    if (compile_obj) {
        StrVec cu_pirs;
        sv_init(&cu_pirs);
        char prefix[128];
        snprintf(prefix, sizeof(prefix), "%s__cu", unit_tag);
        size_t plen = strlen(prefix);

        DIR *d = opendir(work);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strncmp(de->d_name, prefix, plen) == 0 && has_ext_ci(de->d_name, ".pir")) {
                    char full[PATH_MAX];
                    snprintf(full, sizeof(full), "%s/%s", work, de->d_name);
                    sv_push_dup(&cu_pirs, full);
                }
            }
            closedir(d);
        }
        if (cu_pirs.len > 1) {
            qsort(cu_pirs.items, cu_pirs.len, sizeof(char *), cmp_cstr_ptr);
        }

        if (cu_pirs.len > 0) {
            for (size_t i = 0; i < cu_pirs.len; i++) {
                const char *cp = cu_pirs.items[i];
                char co[PATH_MAX];
                snprintf(co, sizeof(co), "%s", cp);
                size_t clen = strlen(co);
                if (clen >= 4) {
                    co[clen - 3] = 'o';
                    co[clen - 2] = '\0';
                }
                char tgt_arg[160];
                snprintf(tgt_arg, sizeof(tgt_arg), "--target=%s", cfg->target);
                char *pcmd[8] = {(char *)cfg->pirc, tgt_arg, (char *)cfg->opt, "-c", (char *)cp, "-o", co, NULL};
                CmdResult cr = run_cmd(pcmd, work, timeout_s, seq);
                if (cr.rc != 0) {
                    trim_copy(cr.err[0] ? cr.err : cr.out, out_detail, 300, detail_sz);
                    cmd_result_free(&cr);
                    sv_free(&cu_pirs);
                    snprintf(out_phase, phase_sz, "pirc");
                    return false;
                }
                cmd_result_free(&cr);
                sv_push_dup(out_objs, co);
            }
            sv_free(&cu_pirs);
        } else {
            sv_free(&cu_pirs);
            char obj_path[PATH_MAX];
            snprintf(obj_path, sizeof(obj_path), "%s/%s.o", work, unit_tag);
            char tgt_arg[160];
            snprintf(tgt_arg, sizeof(tgt_arg), "--target=%s", cfg->target);
            char *pcmd[8] = {(char *)cfg->pirc, tgt_arg, (char *)cfg->opt, "-c", pir_path, "-o", obj_path, NULL};
            CmdResult cr = run_cmd(pcmd, work, timeout_s, seq);
            if (cr.rc != 0) {
                trim_copy(cr.err[0] ? cr.err : cr.out, out_detail, 300, detail_sz);
                cmd_result_free(&cr);
                snprintf(out_phase, phase_sz, "pirc");
                return false;
            }
            cmd_result_free(&cr);
            sv_push_dup(out_objs, obj_path);
        }
    }

    snprintf(out_phase, phase_sz, "ok");
    out_detail[0] = '\0';
    return true;
}

/* ============================================================================
 * Support Library Builder
 * ============================================================================ */

typedef struct {
    char tag[32];
    char status[400];
} SupStatus;

static bool build_support_library(
    const AcvcCfg *cfg,
    const char *base_tmp,
    const MacroTable *macros,
    char *sup_lib_out,
    size_t sup_lib_sz,
    StrVec *sup_objs_out,
    SupStatus sup_status[7],
    size_t *n_sup_status
) {
    static const struct {
        const char *tag;
        const char *rel;
    } support_files[7] = {
        {"repspec", "support/repspec.ada"},
        {"repbody", "support/repbody.ada"},
        {"fcndecl", "support/fcndecl.ada"},
        {"spprt13sp", "support/spprt13sp.tst"},
        {"enumchek", "support/enumchek.ada"},
        {"lencheck", "support/lencheck.ada"},
        {"checkfile", "support/checkfile.ada"},
    };

    path_fmt(sup_lib_out, sup_lib_sz, "%s/support_lib", base_tmp);
    char sup_obj_dir[PATH_MAX];
    path_fmt(sup_obj_dir, sizeof(sup_obj_dir), "%s/support_objs", base_tmp);
    (void)mkdir(sup_lib_out, 0755);
    (void)mkdir(sup_obj_dir, 0755);
    if (!copy_lib_image(cfg->rtl_img, sup_lib_out)) {
        fprintf(stderr, "FATAL: failed copying RTL library image from %s\n", cfg->rtl_img);
        return false;
    }

    StrVec saved_objs;
    sv_init(&saved_objs);
    unsigned long seq = 0;
    *n_sup_status = 0;

    for (int i = 0; i < 7; i++) {
        char fpath[PATH_MAX];
        snprintf(fpath, sizeof(fpath), "%s/%s", cfg->acvc_dir, support_files[i].rel);
        if (!file_exists(fpath)) continue;

        char snap[PATH_MAX];
        path_fmt(snap, sizeof(snap), "%s/snap_%s", base_tmp, support_files[i].tag);
        remove_tree(snap);
        (void)mkdir(snap, 0755);
        (void)copy_lib_image(sup_lib_out, snap);

        size_t src_len = 0;
        char *src = preprocess_source(fpath, macros, &src_len);
        char utag[64];
        snprintf(utag, sizeof(utag), "sup_%s", support_files[i].tag);
        char phase[32], detail[320];
        StrVec unit_objs;
        sv_init(&unit_objs);

        char sup_rec_obj[PATH_MAX];
        path_fmt(sup_rec_obj, sizeof(sup_rec_obj), "%s/%s.o", sup_obj_dir, utag);
        bool ok = compile_unit_in_dir(
            cfg, sup_lib_out, src, src_len, utag, false, true, true, 15.0, false, sup_rec_obj,
            &seq, phase, sizeof(phase), detail, sizeof(detail), &unit_objs
        );
        free(src);

        SupStatus *st = &sup_status[(*n_sup_status)++];
        snprintf(st->tag, sizeof(st->tag), "%s", support_files[i].tag);
        if (ok && unit_objs.len > 0) {
            for (size_t k = 0; k < unit_objs.len; k++) {
                char dst_o[PATH_MAX];
                path_fmt(dst_o, sizeof(dst_o), "%s/%s", sup_obj_dir, path_basename(unit_objs.items[k]));
                (void)copy_file_bytes(unit_objs.items[k], dst_o);
                sv_push_dup(&saved_objs, dst_o);
            }
            snprintf(st->status, sizeof(st->status), "ok");
        } else {
            snprintf(st->status, sizeof(st->status), "%s: %s", phase, detail);
            remove_tree(sup_lib_out);
            (void)mkdir(sup_lib_out, 0755);
            (void)copy_lib_image(snap, sup_lib_out);
        }
        sv_free(&unit_objs);
        remove_tree(snap);
    }

    if (saved_objs.len > 0) {
        char lib_a[PATH_MAX];
        path_fmt(lib_a, sizeof(lib_a), "%s/libacvc_sup.a", sup_obj_dir);
        StrVec ar_cmd;
        sv_init(&ar_cmd);
        sv_push_dup(&ar_cmd, "ar");
        sv_push_dup(&ar_cmd, "rcs");
        sv_push_dup(&ar_cmd, lib_a);
        for (size_t i = 0; i < saved_objs.len; i++) {
            sv_push_dup(&ar_cmd, saved_objs.items[i]);
        }
        CmdResult cr = run_strvec(&ar_cmd, sup_obj_dir, 30.0, &seq);
        cmd_result_free(&cr);
        sv_free(&ar_cmd);
        sv_push_dup(sup_objs_out, lib_a);
    }
    sv_free(&saved_objs);
    return true;
}

/* ============================================================================
 * Per-test execution
 * ============================================================================ */

typedef struct {
    char id[16];
    char cls;
    char chap;
    char status[16];
    char phase[32];
    char detail[420];
} AcvcResult;

static AcvcResult make_acvc_res(const AcvcTest *tc, const char *status, const char *phase, const char *detail) {
    AcvcResult r;
    memset(&r, 0, sizeof(r));
    snprintf(r.id, sizeof(r.id), "%s", tc->id);
    r.cls = tc->cls;
    r.chap = tc->chap;
    snprintf(r.status, sizeof(r.status), "%s", status);
    snprintf(r.phase, sizeof(r.phase), "%s", phase);
    snprintf(r.detail, sizeof(r.detail), "%s", detail ? detail : "");
    return r;
}

static const char *paired_predecessor(const char *tid) {
    static const struct { const char *cur; const char *pred; } pairs[6] = {
        {"ce2108b", "ce2108a"},
        {"ce2108d", "ce2108c"},
        {"ce2108f", "ce2108e"},
        {"ce2108h", "ce2108g"},
        {"ce3112b", "ce3112a"},
        {"ce3112d", "ce3112c"},
    };
    for (int i = 0; i < 6; i++) {
        if (strcmp(tid, pairs[i].cur) == 0) return pairs[i].pred;
    }
    return NULL;
}

static void clean_producer_temps(const char *work) {
    char adalib[PATH_MAX];
    path_fmt(adalib, sizeof(adalib), "%s/ADA__LIB", work);
    remove_tree(adalib);

    DIR *d = opendir(work);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        const char *n = de->d_name;
        if (strncmp(n, "ADA__", 5) == 0 ||
            has_ext_ci(n, ".o") || has_ext_ci(n, ".pir") || has_ext_ci(n, ".bin") ||
            has_ext_ci(n, ".ada") || has_ext_ci(n, ".tst") || has_ext_ci(n, ".dep") ||
            has_ext_ci(n, ".lib")) {
            char full[PATH_MAX];
            path_fmt(full, sizeof(full), "%s/%s", work, n);
            remove_tree(full);
        }
    }
    closedir(d);
}

static bool invoke_ada_binder(
    const AcvcCfg *cfg,
    const char *work,
    size_t main_idx,
    bool skip_checks,
    bool check_only,
    unsigned long *seq,
    char *msg_out,
    size_t msg_sz,
    StrVec *live_objs_out,
    char *b_obj_out,
    size_t b_obj_sz
) {
    char b_pir[PATH_MAX], b_obj[PATH_MAX], objs_txt[PATH_MAX];
    snprintf(b_pir, sizeof(b_pir), "%s/binder_main.pir", work);
    snprintf(b_obj, sizeof(b_obj), "%s/binder_main.o", work);
    snprintf(objs_txt, sizeof(objs_txt), "%s/live_objs.txt", work);
    msg_out[0] = '\0';
    b_obj_out[0] = '\0';

    StrVec cmd;
    sv_init(&cmd);
    char arg[PATH_MAX + 64];
    sv_push_dup(&cmd, cfg->ada83_bind);
    snprintf(arg, sizeof(arg), "--lib=%s/ADA__LIB", work);
    sv_push_dup(&cmd, arg);
    snprintf(arg, sizeof(arg), "--target=%s", cfg->target);
    sv_push_dup(&cmd, arg);
    if (check_only) {
        sv_push_dup(&cmd, "--check-only");
    } else {
        snprintf(arg, sizeof(arg), "--emit-pir=%s", b_pir);
        sv_push_dup(&cmd, arg);
        snprintf(arg, sizeof(arg), "--objs-out=%s", objs_txt);
        sv_push_dup(&cmd, arg);
        snprintf(arg, sizeof(arg), "--main-obj=%s/u%zu.o", work, main_idx);
        sv_push_dup(&cmd, arg);
    }
    if (skip_checks) {
        sv_push_dup(&cmd, "--skip-checks");
    }
    CmdResult cr = run_strvec(&cmd, work, cfg->timeout_s, seq);
    sv_free(&cmd);
    if (cr.rc != 0) {
        trim_copy(cr.err[0] ? cr.err : cr.out, msg_out, 300, msg_sz);
        cmd_result_free(&cr);
        return false;
    }
    cmd_result_free(&cr);

    if (check_only) return true;

    char *txt = read_file_text(objs_txt, NULL);
    const char *p = txt;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        char line[PATH_MAX];
        if (llen >= sizeof(line)) llen = sizeof(line) - 1;
        memcpy(line, p, llen);
        line[llen] = '\0';
        char trimmed[PATH_MAX];
        trim_copy(line, trimmed, sizeof(trimmed) - 1, sizeof(trimmed));
        if (trimmed[0]) sv_push_dup(live_objs_out, trimmed);
        if (!eol) break;
        p = eol + 1;
    }
    free(txt);

    char tgt_arg[160];
    snprintf(tgt_arg, sizeof(tgt_arg), "--target=%s", cfg->target);
    char *pcmd[8] = {(char *)cfg->pirc, tgt_arg, (char *)cfg->opt, "-c", b_pir, "-o", b_obj, NULL};
    CmdResult pr = run_cmd(pcmd, work, cfg->timeout_s, seq);
    if (pr.rc != 0) {
        char tm[300];
        trim_copy(pr.err[0] ? pr.err : pr.out, tm, 280, sizeof(tm));
        snprintf(msg_out, msg_sz, "binder_main.pir: %s", tm);
        cmd_result_free(&pr);
        return false;
    }
    cmd_result_free(&pr);
    snprintf(b_obj_out, b_obj_sz, "%s", b_obj);
    return true;
}

static void append_rt_link_args(StrVec *cmd, const AcvcCfg *cfg, const char *arch,
                                const StrVec *objs, const StrVec *sup_objs, const char *exe) {
    const char *rt_sfx = (strcmp(arch, "arm64") == 0) ? "arm64" : "x64";
    sv_push_dup(cmd, "cc");
    if (strstr(cfg->target, "apple-darwin") != NULL) {
        sv_push_dup(cmd, "-arch");
        sv_push_dup(cmd, arch);
    }
    for (size_t i = 0; i < objs->len; i++) sv_push_dup(cmd, objs->items[i]);
    for (size_t i = 0; i < sup_objs->len; i++) sv_push_dup(cmd, sup_objs->items[i]);

    static const char *const rt_names[5] = {"ada_rt", "ada_io", "ada_task", "pir_rt", "pir_os"};
    for (int i = 0; i < 5; i++) {
        char p[PATH_MAX];
        path_fmt(p, sizeof(p), "%s/build/%s_%s.o", cfg->ada_front_dir, rt_names[i], rt_sfx);
        sv_push_dup(cmd, p);
    }
    sv_push_dup(cmd, "-lm");
    sv_push_dup(cmd, "-lpthread");
    sv_push_dup(cmd, "-o");
    sv_push_dup(cmd, exe);
}

static AcvcResult run_single_test(
    const AcvcTest *tc,
    const AcvcCfg *cfg,
    const char *sup_lib,
    const StrVec *sup_objs,
    const MacroTable *base_macros,
    const char *shared_work
) {
    bool owns_work = (shared_work == NULL);
    char work_buf[PATH_MAX];
    const char *work = shared_work;

    if (owns_work) {
        const char *tmpbase = getenv("TMPDIR");
        if (!tmpbase || !tmpbase[0]) tmpbase = "/tmp";
        char prefix[64];
        snprintf(prefix, sizeof(prefix), "acvc_%s", tc->id);
        if (!make_temp_dir(tmpbase, prefix, work_buf, sizeof(work_buf))) {
            return make_acvc_res(tc, "FAIL", "setup", "mkdir temp dir failed");
        }
        work = work_buf;
    }

    AcvcResult res;
    MacroTable macros;
    mt_clone(base_macros, &macros);
    StrVec objs;
    sv_init(&objs);
    unsigned long seq = 0;

    if (owns_work) {
        const char *pred_id = paired_predecessor(tc->id);
        if (pred_id && tc->files.len > 0) {
            char pdir[PATH_MAX], ppath[PATH_MAX];
            path_dirname(tc->files.items[0], pdir, sizeof(pdir));
            path_fmt(ppath, sizeof(ppath), "%s/%s.ada", pdir, pred_id);
            if (file_exists(ppath)) {
                AcvcTest pred_tc;
                memset(&pred_tc, 0, sizeof(pred_tc));
                snprintf(pred_tc.id, sizeof(pred_tc.id), "%s", pred_id);
                pred_tc.cls = 'c';
                pred_tc.chap = 'e';
                sv_init(&pred_tc.files);
                sv_push_dup(&pred_tc.files, ppath);
                (void)run_single_test(&pred_tc, cfg, sup_lib, sup_objs, base_macros, work);
                sv_free(&pred_tc.files);
                clean_producer_temps(work);
            }
        }
    }

    {
        char w_abs[PATH_MAX];
        resolve_abs_path(work, w_abs, sizeof(w_abs));
        char ns[PATH_MAX + 32];
        snprintf(ns, sizeof(ns), "%s/X2120A", w_abs);
        mt_set(&macros, "NAME_SPECIFICATION1", ns);
        snprintf(ns, sizeof(ns), "%s/X2120B", w_abs);
        mt_set(&macros, "NAME_SPECIFICATION2", ns);
        snprintf(ns, sizeof(ns), "%s/X3119A", w_abs);
        mt_set(&macros, "NAME_SPECIFICATION3", ns);
    }

    if (!copy_lib_image(sup_lib, work)) {
        res = make_acvc_res(tc, "FAIL", "setup", "copy_lib_image failed");
        goto cleanup;
    }

    size_t main_idx = tc->files.len > 0 ? tc->files.len - 1 : 0;
    for (size_t i = 0; i < tc->files.len; i++) {
        const char *base = path_basename(tc->files.items[i]);
        const char *dot = strrchr(base, '.');
        size_t slen = dot ? (size_t)(dot - base) : strlen(base);
        if (slen > 0 && tolower((unsigned char)base[slen - 1]) == 'm') {
            main_idx = i;
            break;
        }
    }

    bool compile_obj = (tc->cls == 'a' || tc->cls == 'c' || tc->cls == 'd' || tc->cls == 'e' || tc->cls == 'l');
    bool use_ada_binder = (tc->cls == 'c' || tc->cls == 'd' || tc->cls == 'e' || tc->cls == 'l') && (tc->files.len > 1);
    bool all_compiled = true;
    char fail_phase[32] = "";
    char fail_detail[420] = "";
    bool passed_by_compile_reject = false;

    for (size_t idx = 0; idx < tc->files.len; idx++) {
        const char *fpath = tc->files.items[idx];
        size_t src_len = 0;
        char *src = preprocess_source(fpath, &macros, &src_len);
        char *src_up = str_to_upper_dup(src, src_len);

        bool is_intentional_err =
            (tc->cls == 'c' || tc->cls == 'e') &&
            (tc->files.len > 1) &&
            strstr(src_up, "-- ERROR:") != NULL &&
            strstr(src_up, "N/A => ERROR") == NULL &&
            strstr(src_up, "NA => ERROR") == NULL &&
            strstr(src_up, "PASSED => ERROR") == NULL;

        bool is_passed_on_err =
            (tc->cls == 'e') &&
            (strstr(src_up, "PASSED => ERROR") != NULL ||
             (tc->files.len == 1 && strstr(src_up, "-- ERROR:") != NULL));
        free(src_up);

        bool is_main = (tc->cls == 'c' || tc->cls == 'd' || tc->cls == 'e' || tc->cls == 'l') &&
                       (idx == main_idx) && (!use_ada_binder);
        bool allow_na = (tc->cls == 'a' || tc->cls == 'c' || tc->cls == 'd' || tc->cls == 'e') &&
                        (has_ext_ci(fpath, ".dep") || has_ext_ci(fpath, ".tst"));

        char rec_obj_buf[PATH_MAX];
        const char *rec_obj = NULL;
        if (use_ada_binder) {
            path_fmt(rec_obj_buf, sizeof(rec_obj_buf), "%s/u%zu.o", work, idx);
            rec_obj = rec_obj_buf;
        }

        char utag[32];
        snprintf(utag, sizeof(utag), "u%zu", idx);
        char phase[32], detail[320];
        StrVec unit_objs;
        sv_init(&unit_objs);
        bool ok = compile_unit_in_dir(
            cfg, work, src, src_len, utag, is_main, true, compile_obj, cfg->timeout_s,
            allow_na, rec_obj, &seq, phase, sizeof(phase), detail, sizeof(detail), &unit_objs
        );
        free(src);

        if (!ok) {
            sv_free(&unit_objs);
            bool is_fe = (strcmp(phase, "parphase") == 0 || strcmp(phase, "libphase") == 0 || strcmp(phase, "semphase") == 0);
            if (is_intentional_err && is_fe) {
                continue;
            }
            if (is_passed_on_err && is_fe) {
                passed_by_compile_reject = true;
                all_compiled = false;
                break;
            }
            all_compiled = false;
            snprintf(fail_phase, sizeof(fail_phase), "%s", phase);
            snprintf(fail_detail, sizeof(fail_detail), "%s: %s", path_basename(fpath), detail);
            break;
        }
        for (size_t k = 0; k < unit_objs.len; k++) {
            sv_push_dup(&objs, unit_objs.items[k]);
        }
        sv_free(&unit_objs);
    }

    /* --- Class A --- */
    if (tc->cls == 'a') {
        if (all_compiled) {
            res = make_acvc_res(tc, "PASS", "ok", "");
        } else if (strcmp(fail_phase, "na_compile") == 0) {
            res = make_acvc_res(tc, "NA", "na_compile", "");
        } else {
            res = make_acvc_res(tc, "FAIL", fail_phase, fail_detail);
        }
        goto cleanup;
    }

    /* --- Class B --- */
    if (tc->cls == 'b') {
        bool is_fe = (strcmp(fail_phase, "parphase") == 0 || strcmp(fail_phase, "libphase") == 0 || strcmp(fail_phase, "semphase") == 0);
        if (!all_compiled && is_fe) {
            res = make_acvc_res(tc, "PASS", fail_phase, "");
        } else if (all_compiled) {
            res = make_acvc_res(tc, "FAIL", "missed_error", "illegal program accepted");
        } else {
            res = make_acvc_res(tc, "FAIL", fail_phase, fail_detail);
        }
        goto cleanup;
    }

    const char *arch = (strncmp(cfg->target, "aarch64", 7) == 0) ? "arm64" : "x86_64";

    /* --- Class L --- */
    if (tc->cls == 'l') {
        bool is_fe = (strcmp(fail_phase, "parphase") == 0 || strcmp(fail_phase, "libphase") == 0 || strcmp(fail_phase, "semphase") == 0);
        if (!all_compiled && is_fe) {
            res = make_acvc_res(tc, "PASS", fail_phase, "");
            goto cleanup;
        }
        if (!all_compiled) {
            res = make_acvc_res(tc, "FAIL", fail_phase, fail_detail);
            goto cleanup;
        }
        if (use_ada_binder) {
            char msg_b[320], b_obj[PATH_MAX];
            StrVec live_objs;
            sv_init(&live_objs);
            bool ok_b = invoke_ada_binder(cfg, work, main_idx, false, false, &seq,
                                          msg_b, sizeof(msg_b), &live_objs, b_obj, sizeof(b_obj));
            if (!ok_b) {
                sv_free(&live_objs);
                res = make_acvc_res(tc, "PASS", "link", msg_b);
                goto cleanup;
            }
            sv_free(&objs);
            objs = live_objs;
            if (b_obj[0]) sv_push_dup(&objs, b_obj);
        }
        char exe[PATH_MAX];
        path_fmt(exe, sizeof(exe), "%s/%s.bin", work, tc->id);
        StrVec lcmd;
        sv_init(&lcmd);
        append_rt_link_args(&lcmd, cfg, arch, &objs, sup_objs, exe);
        CmdResult lr = run_strvec(&lcmd, work, cfg->timeout_s, &seq);
        sv_free(&lcmd);
        if (lr.rc != 0) {
            cmd_result_free(&lr);
            res = make_acvc_res(tc, "PASS", "link_reject", "");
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
        if (rr.rc != 0) {
            cmd_result_free(&rr);
            res = make_acvc_res(tc, "PASS", "elab_reject", "");
            goto cleanup;
        }
        char *out_up = str_to_upper_dup(rr.out, strlen(rr.out));
        bool is_na = (strstr(out_up, "NOT APPLICABLE") != NULL || strstr(out_up, "NOT-APPLICABLE") != NULL);
        free(out_up);
        if (is_na) {
            cmd_result_free(&rr);
            res = make_acvc_res(tc, "NA", "na_runtime", "");
            goto cleanup;
        }
        char det[220];
        trim_copy(rr.out, det, 200, sizeof(det));
        cmd_result_free(&rr);
        res = make_acvc_res(tc, "FAIL", "missed_link_error", det);
        goto cleanup;
    }

    /* --- Classes C, D, E --- */
    if (tc->cls == 'e' && passed_by_compile_reject) {
        res = make_acvc_res(tc, "PASS", "ok", "");
        goto cleanup;
    }
    if (!all_compiled) {
        if (strcmp(fail_phase, "na_compile") == 0) {
            res = make_acvc_res(tc, "NA", "na_compile", "");
        } else {
            res = make_acvc_res(tc, "FAIL", fail_phase, fail_detail);
        }
        goto cleanup;
    }

    if (tc->cls == 'e' && use_ada_binder) {
        char msg_chk[320], dummy_obj[PATH_MAX];
        StrVec dummy_live;
        sv_init(&dummy_live);
        bool ok_chk = invoke_ada_binder(cfg, work, main_idx, false, true, &seq,
                                        msg_chk, sizeof(msg_chk), &dummy_live, dummy_obj, sizeof(dummy_obj));
        sv_free(&dummy_live);
        if (!ok_chk) {
            size_t mlen = 0;
            char *msrc = preprocess_source(tc->files.items[main_idx], &macros, &mlen);
            char *mup = str_to_upper_dup(msrc, mlen);
            bool expect_link_fail = (strstr(mup, "LINKING IS UNSUCCESSFUL") != NULL);
            free(mup);
            free(msrc);
            if (expect_link_fail) {
                res = make_acvc_res(tc, "PASS", "link_reject", msg_chk);
                goto cleanup;
            }
        }
    }

    if (use_ada_binder) {
        char msg_b[320], b_obj[PATH_MAX];
        StrVec live_objs;
        sv_init(&live_objs);
        bool ok_b = invoke_ada_binder(cfg, work, main_idx, true, false, &seq,
                                      msg_b, sizeof(msg_b), &live_objs, b_obj, sizeof(b_obj));
        if (!ok_b) {
            sv_free(&live_objs);
            res = make_acvc_res(tc, "FAIL", "pirc", msg_b);
            goto cleanup;
        }
        sv_free(&objs);
        objs = live_objs;
        if (b_obj[0]) sv_push_dup(&objs, b_obj);
    }

    char exe[PATH_MAX];
    path_fmt(exe, sizeof(exe), "%s/%s.bin", work, tc->id);
    {
        StrVec lcmd;
        sv_init(&lcmd);
        append_rt_link_args(&lcmd, cfg, arch, &objs, sup_objs, exe);
        CmdResult lr = run_strvec(&lcmd, work, cfg->timeout_s, &seq);
        sv_free(&lcmd);
        if (lr.rc != 0) {
            char det[320];
            trim_copy(lr.err, det, 300, sizeof(det));
            cmd_result_free(&lr);
            res = make_acvc_res(tc, "FAIL", "link", det);
            goto cleanup;
        }
        cmd_result_free(&lr);
    }

    {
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
            char det[350];
            snprintf(det, sizeof(det), "timed out after %.1fs", cfg->timeout_s);
            cmd_result_free(&rr);
            res = make_acvc_res(tc, "FAIL", "timeout", det);
            goto cleanup;
        }

        bool has_failed = (strstr(rr.out, "**** ") != NULL && strstr(rr.out, " FAILED ") != NULL);
        bool has_passed = (strstr(rr.out, "====") != NULL && strstr(rr.out, " PASSED ") != NULL);
        bool has_na = (strstr(rr.out, "++++ ") != NULL && strstr(rr.out, " NOT-APPLICABLE ") != NULL);
        bool has_tent = (strstr(rr.out, "!!!! ") != NULL && strstr(rr.out, " TENTATIVELY PASSED ") != NULL);

        if (rr.rc != 0) {
            bool has_exc = (strstr(rr.err, "raised ") != NULL || strstr(rr.out, "raised ") != NULL ||
                            strstr(rr.err, "unhandled exception") != NULL || strstr(rr.out, "unhandled exception") != NULL);
            if (tc->cls == 'e' && has_tent && !has_failed && has_exc) {
                cmd_result_free(&rr);
                res = make_acvc_res(tc, "PASS", "ok", "");
                goto cleanup;
            }
            char te[260], det[320];
            trim_copy(rr.err, te, 250, sizeof(te));
            snprintf(det, sizeof(det), "rc=%d %s", rr.rc, te);
            cmd_result_free(&rr);
            res = make_acvc_res(tc, "FAIL", "runtime_crash", det);
            goto cleanup;
        }

        if (has_failed) {
            char fline[320] = "";
            const char *p = rr.out;
            while (*p) {
                const char *eol = strchr(p, '\n');
                size_t llen = eol ? (size_t)(eol - p) : strlen(p);
                char *lbuf = (char *)malloc(llen + 1);
                if (!lbuf) exit(2);
                memcpy(lbuf, p, llen);
                lbuf[llen] = '\0';
                if (strstr(lbuf, "   * ") != NULL) {
                    trim_copy(lbuf, fline, 300, sizeof(fline));
                    free(lbuf);
                    break;
                }
                free(lbuf);
                if (!eol) break;
                p = eol + 1;
            }
            if (!fline[0]) trim_copy(rr.out, fline, 200, sizeof(fline));
            cmd_result_free(&rr);
            res = make_acvc_res(tc, "FAIL", "runtime_failed", fline);
            goto cleanup;
        }

        if (has_passed || has_na || (tc->cls == 'e' && has_tent)) {
            const char *tag = has_passed ? "PASS" : (has_na ? "NA" : "PASS");
            cmd_result_free(&rr);
            res = make_acvc_res(tc, tag, "ok", "");
            goto cleanup;
        }

        char det[260];
        trim_copy(rr.out, det, 250, sizeof(det));
        cmd_result_free(&rr);
        res = make_acvc_res(tc, "FAIL", "no_result", det);
    }

cleanup:
    sv_free(&objs);
    mt_free(&macros);
    if (owns_work) {
        remove_tree(work);
    }
    return res;
}

/* ============================================================================
 * Worker Pool, Reporting, JSON Output, Main
 * ============================================================================ */

typedef struct {
    const AcvcCfg *cfg;
    const AcvcTest *tests;
    size_t n_tests;
    const char *sup_lib;
    const StrVec *sup_objs;
    const MacroTable *macros;
    AcvcResult *results;
    size_t next_idx;
    size_t done;
    size_t pass_so_far;
    double t0;
    pthread_mutex_t mu;
} PoolState;

static void *worker_main(void *arg) {
    PoolState *ps = (PoolState *)arg;
    for (;;) {
        pthread_mutex_lock(&ps->mu);
        size_t idx = ps->next_idx++;
        pthread_mutex_unlock(&ps->mu);
        if (idx >= ps->n_tests) break;

        AcvcResult r = run_single_test(&ps->tests[idx], ps->cfg, ps->sup_lib, ps->sup_objs, ps->macros, NULL);

        pthread_mutex_lock(&ps->mu);
        ps->results[idx] = r;
        ps->done++;
        bool ok = (strcmp(r.status, "PASS") == 0 || strcmp(r.status, "NA") == 0);
        if (ok) ps->pass_so_far++;

        if (ps->cfg->verbose && !ok) {
            printf("  FAIL %s [%s]: %s\n", r.id, r.phase, r.detail);
            fflush(stdout);
        } else if (ps->done % 250 == 0 || ps->done == ps->n_tests) {
            printf("  progress: %zu/%zu (%zu pass, %zu fail) [%.1fs]\n",
                   ps->done, ps->n_tests, ps->pass_so_far, ps->done - ps->pass_so_far,
                   now_monotonic() - ps->t0);
            fflush(stdout);
        }
        pthread_mutex_unlock(&ps->mu);
    }
    return NULL;
}

static int cmp_acvc_result(const void *a, const void *b) {
    return strcmp(((const AcvcResult *)a)->id, ((const AcvcResult *)b)->id);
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
        size_t ncap = *cap ? *cap * 2 : 64;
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

static void detect_acvc_dir(const char *argv0, char *out, size_t sz) {
    char rp[PATH_MAX];
    if (realpath(argv0, rp) != NULL) {
        char d[PATH_MAX];
        path_dirname(rp, d, sizeof(d));
        char probe[PATH_MAX];
        path_fmt(probe, sizeof(probe), "%s/support", d);
        if (dir_exists(probe)) {
            path_fmt(out, sz, "%s", d);
            return;
        }
    }
    if (dir_exists("tests/acvc83/support")) {
        resolve_abs_path("tests/acvc83", out, sz);
        return;
    }
    resolve_abs_path(".", out, sz);
}

static void print_usage(void) {
    printf(
        "Usage: run_acvc83 [options]\n"
        "Run ACVC 1.11 test suite against ada-pir + pirc\n\n"
        "Options:\n"
        "  --classes LIST       Comma-separated classes (a,b,c,d,e,l) [default: a,b,c,d,e,l]\n"
        "  --chapters LIST      Comma-separated chapters (2,3,4,5,6,7,8,9,a,b,c,d,e)\n"
        "  --filter REGEX       Regex filter on test ID\n"
        "  --jobs N, -j N       Parallel workers\n"
        "  --opt OPT            pirc optimization level (-O0, -O1, -O2) [default: -O0]\n"
        "  --target TRIPLE      Target triple [default: aarch64-apple-darwin]\n"
        "  --pirc PATH          Path to pirc binary\n"
        "  --timeout SECS       Per-step timeout in seconds [default: 12.0]\n"
        "  --include-withdrawn  Include withdrawn ACVC tests\n"
        "  --json FILE          Write full results JSON\n"
        "  --verbose, -v        Print every failure\n"
        "  --max-in-len N       MAX_IN_LEN macro value [default: 200]\n"
        "  -h, --help           Show this help message\n"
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
    AcvcCfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    detect_acvc_dir(argv[0], cfg.acvc_dir, sizeof(cfg.acvc_dir));

    char parent1[PATH_MAX];
    path_dirname(cfg.acvc_dir, parent1, sizeof(parent1));
    path_dirname(parent1, cfg.root_dir, sizeof(cfg.root_dir));

    path_fmt(cfg.ada_front_dir, sizeof(cfg.ada_front_dir), "%s/frontends/ada-pir", cfg.root_dir);
    path_fmt(cfg.diana_bin, sizeof(cfg.diana_bin), "%s/frontends/diana/bin", cfg.root_dir);
    path_fmt(cfg.diana2pir, sizeof(cfg.diana2pir), "%s/bin/diana2pir", cfg.ada_front_dir);
    path_fmt(cfg.ada83_bind, sizeof(cfg.ada83_bind), "%s/bin/ada83_bind", cfg.ada_front_dir);
    path_fmt(cfg.rtl_img, sizeof(cfg.rtl_img), "%s/build/rtl_lib", cfg.ada_front_dir);
    path_fmt(cfg.pirc, sizeof(cfg.pirc), "%s/build/pirc", cfg.root_dir);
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
    snprintf(cfg.opt, sizeof(cfg.opt), "-O0");
    cfg.timeout_s = 12.0;
    cfg.verbose = false;

    const char *classes_arg = "a,b,c,d,e,l";
    const char *chapters_arg = "";
    const char *filter_arg = "";
    const char *json_out = "";
    bool include_withdrawn = false;
    int max_in_len = 200;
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
        } else if (match_opt_val(argc, argv, &i, "--chapters", &val)) {
            chapters_arg = val;
        } else if (match_opt_val(argc, argv, &i, "--filter", &val)) {
            filter_arg = val;
        } else if (match_opt_val(argc, argv, &i, "--jobs", &val) || match_opt_val(argc, argv, &i, "-j", &val)) {
            jobs = atoi(val);
            if (jobs < 1) jobs = 1;
        } else if (match_opt_val(argc, argv, &i, "--opt", &val)) {
            if (strcmp(val, "-O0") != 0 && strcmp(val, "-O1") != 0 && strcmp(val, "-O2") != 0) {
                fprintf(stderr, "Invalid --opt '%s' (expected -O0, -O1, -O2)\n", val);
                return 2;
            }
            snprintf(cfg.opt, sizeof(cfg.opt), "%s", val);
        } else if (match_opt_val(argc, argv, &i, "--target", &val)) {
            snprintf(cfg.target, sizeof(cfg.target), "%s", val);
        } else if (match_opt_val(argc, argv, &i, "--pirc", &val)) {
            resolve_abs_path(val, cfg.pirc, sizeof(cfg.pirc));
        } else if (match_opt_val(argc, argv, &i, "--timeout", &val)) {
            cfg.timeout_s = strtod(val, NULL);
        } else if (strcmp(argv[i], "--include-withdrawn") == 0) {
            include_withdrawn = true;
        } else if (match_opt_val(argc, argv, &i, "--json", &val)) {
            json_out = val;
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            cfg.verbose = true;
        } else if (match_opt_val(argc, argv, &i, "--max-in-len", &val)) {
            max_in_len = atoi(val);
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
            if (c == 'a' || c == 'b' || c == 'c' || c == 'd' || c == 'e' || c == 'l') {
                if (n_classes < sizeof(classes)) classes[n_classes++] = c;
            }
            if (!comma) break;
            p = comma + 1;
        }
        free(copy);
    }

    bool chapters_mask[256] = {false};
    bool has_chapters = false;
    if (chapters_arg[0]) {
        char *copy = strdup(chapters_arg);
        char *p = copy;
        while (*p) {
            char *comma = strchr(p, ',');
            if (comma) *comma = '\0';
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p) {
                chapters_mask[(unsigned char)tolower((unsigned char)*p)] = true;
                has_chapters = true;
            }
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
            return 2;
        }
        has_flt = true;
    }

    MacroTable macros;
    build_macros(&macros, max_in_len);

    AcvcTestVec tests = {NULL, 0, 0};
    int withdrawn_skipped = discover_tests(
        cfg.acvc_dir, classes, n_classes, chapters_mask, has_chapters,
        &flt_re, has_flt, include_withdrawn, &tests
    );
    if (has_flt) regfree(&flt_re);

    double t0 = now_monotonic();
    printf("=== ACVC 1.11 Runner: %zu tests (withdrawn skipped: %d), target=%s, opt=%s, jobs=%d ===\n",
           tests.len, withdrawn_skipped, cfg.target, cfg.opt, jobs);
    fflush(stdout);

    const char *tmpbase = getenv("TMPDIR");
    if (!tmpbase || !tmpbase[0]) tmpbase = "/tmp";
    char base_tmp[PATH_MAX];
    if (!make_temp_dir(tmpbase, "acvc83_sup", base_tmp, sizeof(base_tmp))) {
        fprintf(stderr, "FATAL: failed to create temp dir\n");
        mt_free(&macros);
        return 2;
    }

    char sup_lib[PATH_MAX];
    StrVec sup_objs;
    sv_init(&sup_objs);
    SupStatus sup_status[7];
    size_t n_sup_status = 0;

    if (!build_support_library(&cfg, base_tmp, &macros, sup_lib, sizeof(sup_lib), &sup_objs, sup_status, &n_sup_status)) {
        remove_tree(base_tmp);
        mt_free(&macros);
        return 2;
    }

    printf("Support library: ");
    const char *repbody_status = NULL;
    for (size_t i = 0; i < n_sup_status; i++) {
        if (i > 0) printf(", ");
        const char *colon = strchr(sup_status[i].status, ':');
        if (colon) {
            printf("%s=%.*s", sup_status[i].tag, (int)(colon - sup_status[i].status), sup_status[i].status);
        } else {
            printf("%s=%s", sup_status[i].tag, sup_status[i].status);
        }
        if (strcmp(sup_status[i].tag, "repbody") == 0) {
            repbody_status = sup_status[i].status;
        }
    }
    printf("\n");
    fflush(stdout);

    if (!repbody_status || strcmp(repbody_status, "ok") != 0) {
        printf("FATAL: REPORT package failed to build: %s\n", repbody_status ? repbody_status : "missing");
        sv_free(&sup_objs);
        remove_tree(base_tmp);
        mt_free(&macros);
        return 2;
    }

    AcvcResult *results = (AcvcResult *)calloc(tests.len ? tests.len : 1, sizeof(AcvcResult));
    if (!results) exit(2);

    if (tests.len > 0) {
        int nthreads = jobs;
        if ((size_t)nthreads > tests.len) nthreads = (int)tests.len;
        PoolState ps;
        ps.cfg = &cfg;
        ps.tests = tests.items;
        ps.n_tests = tests.len;
        ps.sup_lib = sup_lib;
        ps.sup_objs = &sup_objs;
        ps.macros = &macros;
        ps.results = results;
        ps.next_idx = 0;
        ps.done = 0;
        ps.pass_so_far = 0;
        ps.t0 = t0;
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

    if (tests.len > 1) {
        qsort(results, tests.len, sizeof(AcvcResult), cmp_acvc_result);
    }

    int cls_pass[256] = {0};
    int cls_total[256] = {0};
    int cls_na[256] = {0};
    GroupCount *by_chap = NULL;
    size_t by_chap_len = 0, by_chap_cap = 0;
    GroupCount *by_phase = NULL;
    size_t by_phase_len = 0, by_phase_cap = 0;

    for (size_t i = 0; i < tests.len; i++) {
        bool is_na = (strcmp(results[i].status, "NA") == 0);
        bool is_pass = (strcmp(results[i].status, "PASS") == 0) || is_na;
        unsigned char c = (unsigned char)results[i].cls;
        cls_total[c]++;
        if (is_pass) cls_pass[c]++;
        if (is_na) cls_na[c]++;
        char ch_s[2] = {results[i].chap, '\0'};
        group_add(&by_chap, &by_chap_len, &by_chap_cap, results[i].cls, ch_s, is_pass);
        if (!is_pass) {
            group_add(&by_phase, &by_phase_len, &by_phase_cap, results[i].cls, results[i].phase, false);
        }
    }

    printf("\n=== SUMMARY BY CLASS ===\n");
    int tot_pass = 0, tot_all = 0;
    for (size_t ci = 0; ci < n_classes; ci++) {
        unsigned char c = (unsigned char)classes[ci];
        if (cls_total[c] == 0) continue;
        double pct = 100.0 * (double)cls_pass[c] / (double)cls_total[c];
        printf("  Class %c: %4d / %4d (%5.1f%%) [N/A=%d]\n",
               toupper(c), cls_pass[c], cls_total[c], pct, cls_na[c]);
        tot_pass += cls_pass[c];
        tot_all += cls_total[c];
    }
    if (tot_all > 0) {
        printf("  TOTAL  : %4d / %4d (%5.1f%%) in %.1fs\n",
               tot_pass, tot_all, 100.0 * (double)tot_pass / (double)tot_all,
               now_monotonic() - t0);
    }

    printf("\n=== FAILURE BREAKDOWN BY (CLASS, PHASE) ===\n");
    if (by_phase_len > 1) {
        qsort(by_phase, by_phase_len, sizeof(GroupCount), cmp_group_desc);
    }
    for (size_t i = 0; i < by_phase_len; i++) {
        printf("  Class %c / %-18s: %4d\n",
               toupper((unsigned char)by_phase[i].cls), by_phase[i].key, by_phase[i].total);
    }

    printf("\n=== PASS RATE BY (CLASS, CHAPTER) ===\n");
    if (by_chap_len > 1) {
        qsort(by_chap, by_chap_len, sizeof(GroupCount), cmp_group_key);
    }
    for (size_t i = 0; i < by_chap_len; i++) {
        double pct = 100.0 * (double)by_chap[i].pass / (double)by_chap[i].total;
        printf("  %c%c: %4d / %4d (%5.1f%%)\n",
               toupper((unsigned char)by_chap[i].cls),
               toupper((unsigned char)by_chap[i].key[0]),
               by_chap[i].pass, by_chap[i].total, pct);
    }

    if (json_out[0]) {
        FILE *jf = fopen(json_out, "wb");
        if (!jf) {
            perror("fopen json");
        } else {
            fputs("{\n  \"support\": {\n", jf);
            for (size_t i = 0; i < n_sup_status; i++) {
                fputs("    ", jf);
                json_write_str(jf, sup_status[i].tag);
                fputs(": ", jf);
                json_write_str(jf, sup_status[i].status);
                fprintf(jf, "%s\n", (i + 1 < n_sup_status) ? "," : "");
            }
            fputs("  },\n  \"results\": [\n", jf);
            for (size_t i = 0; i < tests.len; i++) {
                char cls_s[2] = {results[i].cls, '\0'};
                char ch_s[2] = {results[i].chap, '\0'};
                fputs("    {\"id\": ", jf);
                json_write_str(jf, results[i].id);
                fputs(", \"class\": ", jf);
                json_write_str(jf, cls_s);
                fputs(", \"chapter\": ", jf);
                json_write_str(jf, ch_s);
                fputs(", \"status\": ", jf);
                json_write_str(jf, results[i].status);
                fputs(", \"phase\": ", jf);
                json_write_str(jf, results[i].phase);
                fputs(", \"detail\": ", jf);
                json_write_str(jf, results[i].detail);
                fprintf(jf, "}%s\n", (i + 1 < tests.len) ? "," : "");
            }
            fputs("  ]\n}\n", jf);
            fclose(jf);
            printf("\nWrote detailed results to %s\n", json_out);
        }
    }

    free(by_chap);
    free(by_phase);
    free(results);
    sv_free(&sup_objs);
    remove_tree(base_tmp);
    mt_free(&macros);
    for (size_t i = 0; i < tests.len; i++) {
        sv_free(&tests.items[i].files);
    }
    free(tests.items);

    return (tot_pass == tot_all) ? 0 : 1;
}
