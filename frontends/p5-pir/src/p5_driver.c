/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * p5-pir: Unified ISO/IEC 7185 Standard Pascal -> PIR v1.0.0 HIR compiler driver.
 * Runs the self-hosted Pascal-P5 frontend (`pcom`) and lowers its P5 intermediate
 * code in-process via `p5_lower_file` into verified PIR v1.0.0 HIR.
 *
 * Strict C99 + POSIX, zero external dependencies.
 */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "p5_to_pir.h"

static bool is_executable(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    return access(path, X_OK) == 0;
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
#endif
    if (!raw[0] && argv0) {
        if (realpath(argv0, raw) == NULL) {
            snprintf(raw, sizeof(raw), "%s", argv0);
        }
    }
    char resolved[PATH_MAX];
    const char *src = realpath(raw, resolved) ? resolved : raw;
    const char *slash = strrchr(src, '/');
    if (!slash) {
        snprintf(out, out_sz, ".");
        return true;
    }
    size_t dlen = (size_t)(slash - src);
    if (dlen == 0) {
        snprintf(out, out_sz, "/");
        return true;
    }
    if (dlen >= out_sz) dlen = out_sz - 1;
    memcpy(out, src, dlen);
    out[dlen] = '\0';
    return true;
}

static bool find_pcom(const char *argv0, const char *override, char *out, size_t out_sz) {
    if (override && override[0]) {
        snprintf(out, out_sz, "%s", override);
        return is_executable(out);
    }
    const char *env_pcom = getenv("P5_PCOM");
    if (env_pcom && env_pcom[0] && is_executable(env_pcom)) {
        snprintf(out, out_sz, "%s", env_pcom);
        return true;
    }
    char dir[PATH_MAX];
    if (get_exe_dir(argv0, dir, sizeof(dir))) {
        /* 1. Sibling bin/pcom (repo build layout) */
        snprintf(out, out_sz, "%s/pcom", dir);
        if (is_executable(out)) return true;
        /* 2. Release tarball layout: <prefix>/bin/p5-pir -> <prefix>/lib/p5-pir/bin/pcom */
        snprintf(out, out_sz, "%s/../lib/p5-pir/bin/pcom", dir);
        if (is_executable(out)) return true;
        /* 3. Stage 2 build dir fallback */
        snprintf(out, out_sz, "%s/../build/stage2/pcom", dir);
        if (is_executable(out)) return true;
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
        setenv("P5_PRD", pas_path, 1);
        setenv("P5_PRR", p5_path, 1);
        int lfd = open(lst_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (lfd >= 0) {
            dup2(lfd, STDOUT_FILENO);
            close(lfd);
        }
        execl(pcom_path, pcom_path, (char *)NULL);
        perror(pcom_path);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        perror("waitpid");
        return -1;
    }
    if (!WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

static bool pcom_had_errors(const char *lst_path, bool dump_always) {
    FILE *fp = fopen(lst_path, "rb");
    if (!fp) return true;
    bool had_err = false;
    bool saw_summary = false;
    char buf[1024];
    while (fgets(buf, sizeof(buf), fp)) {
        const char *p = strstr(buf, "Errors in program:");
        if (p) {
            saw_summary = true;
            long n = strtol(p + 18, NULL, 10);
            if (n != 0) had_err = true;
        }
        if (strstr(buf, "*** Error:")) had_err = true;
    }
    if (!saw_summary) had_err = true;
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
    while ((nr = fread(buf, 1, sizeof(buf), src)) > 0) {
        if (fwrite(buf, 1, nr, dst) != nr) {
            perror("fwrite");
            fclose(src);
            if (dst_path) fclose(dst);
            return 1;
        }
    }
    fclose(src);
    if (dst_path) fclose(dst);
    return 0;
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
        "  --list                Print Pascal-P5 compiler listing to stderr\n"
        "  -h, --help            Show this help message\n");
}

int main(int argc, char **argv) {
    const char *in_path = NULL;
    const char *out_path = NULL;
    const char *target = NULL;
    const char *emit_pcode = NULL;
    const char *pcom_override = NULL;
    bool checks = true;
    bool pcode_only = false;
    bool show_list = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            target = argv[i] + 9;
        } else if (strcmp(argv[i], "--no-checks") == 0) {
            checks = false;
        } else if (strcmp(argv[i], "--emit-pcode") == 0 && i + 1 < argc) {
            emit_pcode = argv[++i];
        } else if (strcmp(argv[i], "--pcode-only") == 0) {
            pcode_only = true;
        } else if (strncmp(argv[i], "--pcom=", 7) == 0) {
            pcom_override = argv[i] + 7;
        } else if (strcmp(argv[i], "--list") == 0) {
            show_list = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "p5-pir: unknown option '%s'\n", argv[i]);
            return 1;
        } else {
            in_path = argv[i];
        }
    }

    if (!in_path) {
        print_usage();
        return 1;
    }

    char pcom_path[PATH_MAX];
    if (!find_pcom(argv[0], pcom_override, pcom_path, sizeof(pcom_path))) {
        fprintf(stderr, "p5-pir: cannot locate pcom binary (use --pcom=<path> or P5_PCOM)\n");
        return 1;
    }

    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !tmpdir[0]) tmpdir = "/tmp";

    char tmp_p5[PATH_MAX];
    char tmp_lst[PATH_MAX];
    snprintf(tmp_p5, sizeof(tmp_p5), "%s/p5pir_XXXXXX", tmpdir);
    snprintf(tmp_lst, sizeof(tmp_lst), "%s/p5lst_XXXXXX", tmpdir);

    int fd_p5 = mkstemp(tmp_p5);
    if (fd_p5 < 0) { perror("mkstemp"); return 1; }
    close(fd_p5);

    int fd_lst = mkstemp(tmp_lst);
    if (fd_lst < 0) { unlink(tmp_p5); perror("mkstemp"); return 1; }
    close(fd_lst);

    int rc = run_pcom(pcom_path, in_path, tmp_p5, tmp_lst);
    bool err = (rc != 0) || pcom_had_errors(tmp_lst, show_list);
    if (err) {
        unlink(tmp_p5);
        unlink(tmp_lst);
        return 1;
    }

    if (emit_pcode) {
        if (copy_file(tmp_p5, emit_pcode) != 0) {
            unlink(tmp_p5);
            unlink(tmp_lst);
            return 1;
        }
    }

    int res = 0;
    if (pcode_only) {
        res = copy_file(tmp_p5, out_path);
    } else {
        res = p5_lower_file(tmp_p5, out_path, target, checks);
    }

    unlink(tmp_p5);
    unlink(tmp_lst);
    return res;
}
