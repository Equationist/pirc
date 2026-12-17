/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * p5-pir: Unified ISO/IEC 7185 Standard Pascal -> PIR v1.0.0 HIR compiler driver.
 * Runs the self-hosted Pascal-P5 frontend (`pcom`) and self-hosted P5 -> PIR
 * lowerer (`p5_to_pir`) to produce verified PIR v1.0.0 HIR.
 *
 * Strict C99 + POSIX, zero external dependencies.
 */

#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#elif defined(__FreeBSD__)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif

static char g_tmp_p5[PATH_MAX];
static char g_tmp_lst[PATH_MAX];
static char g_tmp_pir[PATH_MAX];

static void cleanup_temps(void) {
    if (g_tmp_p5[0]) {
        unlink(g_tmp_p5);
        g_tmp_p5[0] = '\0';
    }
    if (g_tmp_lst[0]) {
        unlink(g_tmp_lst);
        g_tmp_lst[0] = '\0';
    }
    if (g_tmp_pir[0]) {
        unlink(g_tmp_pir);
        g_tmp_pir[0] = '\0';
    }
}

static bool is_executable(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    return access(path, X_OK) == 0;
}

static bool find_in_path(const char *name, char *out, size_t out_sz) {
    const char *path_env = getenv("PATH");
    if (!path_env || !path_env[0]) return false;
    const char *p = path_env;
    for (;;) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        char cand[PATH_MAX];
        int n;
        if (dlen == 0) {
            n = snprintf(cand, sizeof(cand), "./%s", name);
        } else {
            n = snprintf(cand, sizeof(cand), "%.*s/%s", (int)dlen, p, name);
        }
        if (n >= 0 && (size_t)n < sizeof(cand) && is_executable(cand)) {
            int cn = snprintf(out, out_sz, "%s", cand);
            return cn >= 0 && (size_t)cn < out_sz;
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

static bool get_exe_dir(const char *argv0, char *out, size_t out_sz) {
    char raw[PATH_MAX];
    raw[0] = '\0';
#ifdef __APPLE__
    uint32_t sz = (uint32_t)sizeof(raw);
    if (_NSGetExecutablePath(raw, &sz) != 0) raw[0] = '\0';
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", raw, sizeof(raw) - 1);
    if (n > 0) raw[n] = '\0';
#elif defined(__FreeBSD__) && defined(KERN_PROC_PATHNAME)
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1 };
    size_t sz = sizeof(raw);
    if (sysctl(mib, 4, raw, &sz, NULL, 0) != 0) raw[0] = '\0';
#endif
    if (!raw[0] && argv0 && argv0[0]) {
        if (strchr(argv0, '/') != NULL) {
            if (realpath(argv0, raw) == NULL) {
                int an = snprintf(raw, sizeof(raw), "%s", argv0);
                if (an < 0 || (size_t)an >= sizeof(raw)) raw[0] = '\0';
            }
        } else {
            char found[PATH_MAX];
            if (find_in_path(argv0, found, sizeof(found))) {
                if (realpath(found, raw) == NULL) {
                    int fn = snprintf(raw, sizeof(raw), "%s", found);
                    if (fn < 0 || (size_t)fn >= sizeof(raw)) raw[0] = '\0';
                }
            }
        }
    }
    char resolved[PATH_MAX];
    const char *src = (raw[0] && realpath(raw, resolved)) ? resolved : raw;
    const char *slash = strrchr(src, '/');
    if (!slash) {
        int dn = snprintf(out, out_sz, ".");
        return dn >= 0 && (size_t)dn < out_sz;
    }
    size_t dlen = (size_t)(slash - src);
    if (dlen == 0) {
        int rn = snprintf(out, out_sz, "/");
        return rn >= 0 && (size_t)rn < out_sz;
    }
    if (dlen >= out_sz) return false;
    memcpy(out, src, dlen);
    out[dlen] = '\0';
    return true;
}

static bool find_tool(const char *argv0, const char *override, const char *env_var,
                      const char *tool_name, char *out, size_t out_sz) {
    int n;
    if (override && override[0]) {
        n = snprintf(out, out_sz, "%s", override);
        if (n < 0 || (size_t)n >= out_sz) return false;
        return is_executable(out);
    }
    const char *env_val = getenv(env_var);
    if (env_val && env_val[0]) {
        n = snprintf(out, out_sz, "%s", env_val);
        if (n >= 0 && (size_t)n < out_sz && is_executable(out)) return true;
    }
    char dir[PATH_MAX];
    if (get_exe_dir(argv0, dir, sizeof(dir))) {
        /* 1. Sibling bin/<tool> (repo build layout) */
        n = snprintf(out, out_sz, "%s/%s", dir, tool_name);
        if (n >= 0 && (size_t)n < out_sz && is_executable(out)) return true;
        /* 2. Release tarball layout: <prefix>/bin/p5-pir -> <prefix>/lib/p5-pir/bin/<tool> */
        n = snprintf(out, out_sz, "%s/../lib/p5-pir/bin/%s", dir, tool_name);
        if (n >= 0 && (size_t)n < out_sz && is_executable(out)) return true;
        /* 3. Stage 2 build dir fallback */
        n = snprintf(out, out_sz, "%s/../build/stage2/%s", dir, tool_name);
        if (n >= 0 && (size_t)n < out_sz && is_executable(out)) return true;
    }
    return false;
}

static int run_pcom(const char *pcom_path, const char *pas_path,
                    const char *p5_path, const char *lst_path) {
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return -1;
    }
    if (pid == 0) {
        if (setenv("P5_PRD", pas_path, 1) != 0 || setenv("P5_PRR", p5_path, 1) != 0) {
            perror("setenv");
            _exit(126);
        }
        int lfd = open(lst_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (lfd < 0) {
            perror(lst_path);
            _exit(126);
        }
        if (lfd != STDOUT_FILENO) {
            if (dup2(lfd, STDOUT_FILENO) < 0) {
                perror("dup2");
                close(lfd);
                _exit(126);
            }
            close(lfd);
        }
        execl(pcom_path, pcom_path, (char *)NULL);
        perror(pcom_path);
        _exit(127);
    }
    int status = 0;
    pid_t w;
    do {
        w = waitpid(pid, &status, 0);
    } while (w < 0 && errno == EINTR);
    if (w < 0) {
        perror("waitpid");
        return -1;
    }
    if (WIFSIGNALED(status)) {
        fprintf(stderr, "p5-pir: pcom terminated by signal %d\n", WTERMSIG(status));
        return -1;
    }
    if (!WIFEXITED(status)) {
        fprintf(stderr, "p5-pir: pcom did not exit normally\n");
        return -1;
    }
    return WEXITSTATUS(status);
}

static bool write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t nw = write(fd, buf + off, len - off);
        if (nw < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += (size_t)nw;
    }
    return true;
}

static int run_p5_to_pir(const char *lower_path, const char *p5_path,
                         const char *pir_path, const char *target, bool checks) {
    int in_pipe[2];
    int out_pipe[2];
    if (pipe(in_pipe) != 0) {
        perror("pipe");
        return 1;
    }
    if (pipe(out_pipe) != 0) {
        perror("pipe");
        close(in_pipe[0]);
        close(in_pipe[1]);
        return 1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return 1;
    }
    if (pid == 0) {
        close(in_pipe[1]);
        close(out_pipe[0]);
        if (setenv("P5_PRD", p5_path, 1) != 0 || setenv("P5_PRR", pir_path, 1) != 0) {
            perror("setenv");
            _exit(126);
        }
        if (in_pipe[0] != STDIN_FILENO) {
            if (dup2(in_pipe[0], STDIN_FILENO) < 0) {
                perror("dup2");
                _exit(126);
            }
            close(in_pipe[0]);
        }
        if (out_pipe[1] != STDOUT_FILENO) {
            if (dup2(out_pipe[1], STDOUT_FILENO) < 0) {
                perror("dup2");
                _exit(126);
            }
            close(out_pipe[1]);
        }
        execl(lower_path, lower_path, (char *)NULL);
        perror(lower_path);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);

    int host_be = 0;
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    host_be = 1;
#endif
    char cfg_buf[512];
    int cfg_n = snprintf(cfg_buf, sizeof(cfg_buf), "%d\n%s\n%d\n",
                         checks ? 1 : 0, target ? target : "", host_be);
    if (cfg_n > 0 && (size_t)cfg_n < sizeof(cfg_buf)) {
        (void)write_all(in_pipe[1], cfg_buf, (size_t)cfg_n);
    }
    close(in_pipe[1]);

    bool saw_err_out = false;
    char rbuf[1024];
    for (;;) {
        ssize_t nr = read(out_pipe[0], rbuf, sizeof(rbuf));
        if (nr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (nr == 0) break;
        saw_err_out = true;
        (void)fwrite(rbuf, 1, (size_t)nr, stderr);
    }
    close(out_pipe[0]);

    int status = 0;
    pid_t w;
    do {
        w = waitpid(pid, &status, 0);
    } while (w < 0 && errno == EINTR);
    if (w < 0) {
        perror("waitpid");
        return 1;
    }
    if (WIFSIGNALED(status)) {
        fprintf(stderr, "p5-pir: p5_to_pir terminated by signal %d\n", WTERMSIG(status));
        return 1;
    }
    if (!WIFEXITED(status)) {
        fprintf(stderr, "p5-pir: p5_to_pir did not exit normally\n");
        return 1;
    }
    if (WEXITSTATUS(status) != 0 || saw_err_out) {
        return 1;
    }
    return 0;
}

static bool pcom_had_errors(const char *lst_path, bool dump_always) {
    FILE *fp = fopen(lst_path, "rb");
    if (!fp) return true;
    bool had_err = false;
    bool saw_summary = false;
    bool last_summary_valid = false;
    long last_summary_errs = 0;
    bool at_line_start = true;
    char buf[1024];
    while (fgets(buf, sizeof(buf), fp)) {
        size_t len = strlen(buf);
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
        at_line_start = (len > 0 && buf[len - 1] == '\n');
    }
    if (!saw_summary || !last_summary_valid || last_summary_errs != 0) {
        had_err = true;
    }
    if (had_err || dump_always) {
        rewind(fp);
        size_t nr = 0;
        while ((nr = fread(buf, 1, sizeof(buf), fp)) > 0) {
            fwrite(buf, 1, nr, stderr);
        }
    }
    fclose(fp);
    return had_err;
}

static int copy_file(const char *src_path, const char *dst_path) {
    FILE *src = fopen(src_path, "rb");
    if (!src) { perror(src_path); return 1; }
    FILE *dst = dst_path ? fopen(dst_path, "wb") : stdout;
    if (!dst) { perror(dst_path); fclose(src); return 1; }
    char buf[8192];
    size_t nr = 0;
    int rc = 0;
    while ((nr = fread(buf, 1, sizeof(buf), src)) > 0) {
        if (fwrite(buf, 1, nr, dst) != nr) {
            perror("fwrite");
            rc = 1;
            break;
        }
    }
    if (rc == 0 && ferror(src)) {
        perror(src_path);
        rc = 1;
    }
    fclose(src);
    if ((dst_path ? fclose(dst) : fflush(dst)) != 0) {
        perror(dst_path ? dst_path : "stdout");
        rc = 1;
    }
    return rc;
}

static void print_usage(void) {
    fprintf(stderr,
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
                fprintf(stderr, "p5-pir: option '-o' requires an argument\n");
                return 1;
            }
            out_path = argv[++i];
        } else if (!end_opts && strncmp(argv[i], "--target=", 9) == 0) {
            target = argv[i] + 9;
        } else if (!end_opts && strcmp(argv[i], "--no-checks") == 0) {
            checks = false;
        } else if (!end_opts && strcmp(argv[i], "--emit-pcode") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "p5-pir: option '--emit-pcode' requires an argument\n");
                return 1;
            }
            emit_pcode = argv[++i];
        } else if (!end_opts && strcmp(argv[i], "--pcode-only") == 0) {
            pcode_only = true;
        } else if (!end_opts && strncmp(argv[i], "--pcom=", 7) == 0) {
            if (argv[i][7] == '\0') {
                fprintf(stderr, "p5-pir: option '--pcom=' requires a non-empty path\n");
                return 1;
            }
            pcom_override = argv[i] + 7;
        } else if (!end_opts && strncmp(argv[i], "--p5-to-pir=", 12) == 0) {
            if (argv[i][12] == '\0') {
                fprintf(stderr, "p5-pir: option '--p5-to-pir=' requires a non-empty path\n");
                return 1;
            }
            lower_override = argv[i] + 12;
        } else if (!end_opts && strcmp(argv[i], "--list") == 0) {
            show_list = true;
        } else if (!end_opts && (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)) {
            print_usage();
            return 0;
        } else if (!end_opts && argv[i][0] == '-') {
            fprintf(stderr, "p5-pir: unknown option '%s'\n", argv[i]);
            return 1;
        } else {
            if (in_path != NULL) {
                fprintf(stderr, "p5-pir: multiple input files specified ('%s' and '%s')\n",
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

    char pcom_path[PATH_MAX];
    if (!find_tool(argv[0], pcom_override, "P5_PCOM", "pcom", pcom_path, sizeof(pcom_path))) {
        fprintf(stderr, "p5-pir: cannot locate pcom binary (use --pcom=<path> or P5_PCOM)\n");
        return 1;
    }

    char lower_path[PATH_MAX];
    lower_path[0] = '\0';
    if (!pcode_only) {
        if (!find_tool(argv[0], lower_override, "P5_TO_PIR", "p5_to_pir",
                       lower_path, sizeof(lower_path))) {
            fprintf(stderr, "p5-pir: cannot locate p5_to_pir binary (use --p5-to-pir=<path> or P5_TO_PIR)\n");
            return 1;
        }
    }

    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !tmpdir[0]) tmpdir = "/tmp";

    atexit(cleanup_temps);

    int np5 = snprintf(g_tmp_p5, sizeof(g_tmp_p5), "%s/p5pir_XXXXXX", tmpdir);
    if (np5 < 0 || (size_t)np5 >= sizeof(g_tmp_p5)) {
        g_tmp_p5[0] = '\0';
        fprintf(stderr, "p5-pir: TMPDIR path too long\n");
        return 1;
    }
    int fd_p5 = mkstemp(g_tmp_p5);
    if (fd_p5 < 0) {
        g_tmp_p5[0] = '\0';
        perror("mkstemp");
        return 1;
    }
    close(fd_p5);

    int nlst = snprintf(g_tmp_lst, sizeof(g_tmp_lst), "%s/p5lst_XXXXXX", tmpdir);
    if (nlst < 0 || (size_t)nlst >= sizeof(g_tmp_lst)) {
        g_tmp_lst[0] = '\0';
        cleanup_temps();
        fprintf(stderr, "p5-pir: TMPDIR path too long\n");
        return 1;
    }
    int fd_lst = mkstemp(g_tmp_lst);
    if (fd_lst < 0) {
        g_tmp_lst[0] = '\0';
        cleanup_temps();
        perror("mkstemp");
        return 1;
    }
    close(fd_lst);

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
        res = run_p5_to_pir(lower_path, g_tmp_p5, out_path, target, checks);
    } else {
        int npir = snprintf(g_tmp_pir, sizeof(g_tmp_pir), "%s/p5out_XXXXXX", tmpdir);
        if (npir < 0 || (size_t)npir >= sizeof(g_tmp_pir)) {
            g_tmp_pir[0] = '\0';
            cleanup_temps();
            fprintf(stderr, "p5-pir: TMPDIR path too long\n");
            return 1;
        }
        int fd_pir = mkstemp(g_tmp_pir);
        if (fd_pir < 0) {
            g_tmp_pir[0] = '\0';
            cleanup_temps();
            perror("mkstemp");
            return 1;
        }
        close(fd_pir);
        res = run_p5_to_pir(lower_path, g_tmp_p5, g_tmp_pir, target, checks);
        if (res == 0) {
            res = copy_file(g_tmp_pir, NULL);
        }
    }

    cleanup_temps();
    return res;
}
