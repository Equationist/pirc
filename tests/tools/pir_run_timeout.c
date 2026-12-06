/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * pir_run_timeout: tiny strict-C99 POSIX test execution helper.
 *
 * Modes:
 *   1. Timeout command runner:
 *        pir_run_timeout [--stdout FILE] [--stderr FILE] [--stdin-null]
 *                        [--devnull] [--timeout-rc N] <secs> <cmd> [args...]
 *      Runs <cmd> in its own process group. If <secs> > 0 and it exceeds the
 *      timeout, kills the entire process group with SIGKILL and returns
 *      timeout-rc (default 124). Otherwise returns child's exit code (or
 *      128 + signal).
 *
 *   2. AVR/UART exit-code file poller:
 *        pir_run_timeout --poll-byte <secs> <ec_file> <cmd> [args...]
 *      Removes <ec_file>, spawns <cmd> in its own process group with stdio
 *      redirected to /dev/null, polls <ec_file> every 4ms until size > 0 or
 *      <secs> elapses. Once non-empty, sleeps 8ms, reads the first byte,
 *      kills the child process group, waits, and exits with that byte (0..255).
 *      Exits 255 on timeout or read failure.
 *
 *   3. Binary-safe <<PIR_EXIT:NNN>> stripper and exit-code extractor:
 *        pir_run_timeout --strip-pir-exit <raw_file> <out_file>
 *      Scans <raw_file> for <<PIR_EXIT:<digits>>> markers, writes all bytes
 *      before the first marker to <out_file> (or the entire input if none),
 *      and exits with the numeric code from the last marker (mod 256), or 255
 *      if no marker was found.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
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
        /* continue sleeping */
    }
}

static void kill_pgrp_and_wait(pid_t pid) {
    if (pid <= 0) {
        return;
    }
    (void)kill(-pid, SIGKILL);
    (void)kill(pid, SIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        /* retry */
    }
}

static int decode_wait_status(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return 1;
}

static int do_strip_pir_exit(const char *raw_path, const char *out_path) {
    FILE *fi = fopen(raw_path, "rb");
    if (!fi) {
        return 255;
    }
    if (fseek(fi, 0, SEEK_END) != 0) {
        fclose(fi);
        return 255;
    }
    long sz = ftell(fi);
    if (sz < 0) {
        fclose(fi);
        return 255;
    }
    if (fseek(fi, 0, SEEK_SET) != 0) {
        fclose(fi);
        return 255;
    }

    size_t len = (size_t)sz;
    unsigned char *buf = NULL;
    if (len > 0) {
        buf = (unsigned char *)malloc(len);
        if (!buf) {
            fclose(fi);
            return 255;
        }
        size_t got = fread(buf, 1, len, fi);
        len = got;
    }
    fclose(fi);

    const char *prefix = "<<PIR_EXIT:";
    const size_t plen = 11;
    bool found = false;
    size_t first_pos = len;
    unsigned long last_rc = 255;

    for (size_t i = 0; i + plen + 3 <= len; i++) {
        if (memcmp(buf + i, prefix, plen) != 0) {
            continue;
        }
        size_t j = i + plen;
        if (j >= len || !isdigit((unsigned char)buf[j])) {
            continue;
        }
        unsigned long val = 0;
        while (j < len && isdigit((unsigned char)buf[j])) {
            val = val * 10UL + (unsigned long)(buf[j] - '0');
            j++;
        }
        if (j + 1 < len && buf[j] == '>' && buf[j + 1] == '>') {
            if (!found) {
                first_pos = i;
                found = true;
            }
            last_rc = val;
        }
    }

    FILE *fo = fopen(out_path, "wb");
    if (!fo) {
        free(buf);
        return 255;
    }
    size_t write_len = found ? first_pos : len;
    if (write_len > 0 && fwrite(buf, 1, write_len, fo) != write_len) {
        fclose(fo);
        free(buf);
        return 255;
    }
    fclose(fo);
    free(buf);

    if (!found) {
        return 255;
    }
    return (int)(last_rc & 0xffUL);
}

static int do_poll_byte(double secs, const char *ec_path, char **cmd) {
    (void)unlink(ec_path);

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 255;
    }
    if (pid == 0) {
        if (setsid() < 0) {
            (void)setpgid(0, 0);
        }
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        execvp(cmd[0], cmd);
        _exit(127);
    }
    (void)setpgid(pid, pid);

    double t0 = now_monotonic();
    int ec = 255;
    bool child_exited = false;
    int status = 0;

    for (;;) {
        struct stat st;
        if (stat(ec_path, &st) == 0 && st.st_size > 0) {
            sleep_ms(8);
            int fd = open(ec_path, O_RDONLY);
            if (fd >= 0) {
                unsigned char b = 255;
                if (read(fd, &b, 1) == 1) {
                    ec = (int)b;
                }
                close(fd);
            }
            break;
        }
        if (!child_exited) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                child_exited = true;
                /* Check once more on the next iteration before giving up */
                continue;
            }
        } else {
            break;
        }
        if (secs > 0.0 && (now_monotonic() - t0) >= secs) {
            break;
        }
        sleep_ms(4);
    }

    if (!child_exited) {
        kill_pgrp_and_wait(pid);
    }
    return ec;
}

static void usage(void) {
    fprintf(stderr,
            "Usage:\n"
            "  pir_run_timeout [--stdout F] [--stderr F] [--stdin-null] [--devnull] [--timeout-rc N] <secs> <cmd> [args...]\n"
            "  pir_run_timeout --poll-byte <secs> <ec_file> <cmd> [args...]\n"
            "  pir_run_timeout --strip-pir-exit <raw_file> <out_file>\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 2;
    }

    if (strcmp(argv[1], "--strip-pir-exit") == 0) {
        if (argc != 4) {
            usage();
            return 2;
        }
        return do_strip_pir_exit(argv[2], argv[3]);
    }

    if (strcmp(argv[1], "--poll-byte") == 0) {
        if (argc < 5) {
            usage();
            return 2;
        }
        char *endp = NULL;
        double secs = strtod(argv[2], &endp);
        if (!endp || *endp != '\0' || secs < 0.0) {
            fprintf(stderr, "pir_run_timeout: invalid seconds '%s'\n", argv[2]);
            return 2;
        }
        return do_poll_byte(secs, argv[3], &argv[4]);
    }

    const char *stdout_path = NULL;
    const char *stderr_path = NULL;
    bool stdin_null = false;
    bool devnull_out = false;
    int timeout_rc = 124;

    int idx = 1;
    while (idx < argc && strncmp(argv[idx], "--", 2) == 0) {
        if (strcmp(argv[idx], "--") == 0) {
            idx++;
            break;
        } else if (strcmp(argv[idx], "--stdout") == 0 && idx + 1 < argc) {
            stdout_path = argv[idx + 1];
            idx += 2;
        } else if (strcmp(argv[idx], "--stderr") == 0 && idx + 1 < argc) {
            stderr_path = argv[idx + 1];
            idx += 2;
        } else if (strcmp(argv[idx], "--stdin-null") == 0) {
            stdin_null = true;
            idx++;
        } else if (strcmp(argv[idx], "--devnull") == 0) {
            devnull_out = true;
            idx++;
        } else if (strcmp(argv[idx], "--timeout-rc") == 0 && idx + 1 < argc) {
            timeout_rc = atoi(argv[idx + 1]);
            idx += 2;
        } else {
            fprintf(stderr, "pir_run_timeout: unknown option '%s'\n", argv[idx]);
            usage();
            return 2;
        }
    }

    if (idx + 2 > argc) {
        usage();
        return 2;
    }

    char *endp = NULL;
    double secs = strtod(argv[idx], &endp);
    if (!endp || *endp != '\0' || secs < 0.0) {
        fprintf(stderr, "pir_run_timeout: invalid seconds '%s'\n", argv[idx]);
        return 2;
    }
    idx++;

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 126;
    }
    if (pid == 0) {
        if (setsid() < 0) {
            (void)setpgid(0, 0);
        }
        if (stdin_null || isatty(STDIN_FILENO)) {
            int fd = open("/dev/null", O_RDONLY);
            if (fd >= 0) {
                (void)dup2(fd, STDIN_FILENO);
                if (fd > STDERR_FILENO) close(fd);
            }
        }
        if (stdout_path) {
            int fd = open(stdout_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd < 0) _exit(126);
            (void)dup2(fd, STDOUT_FILENO);
            if (fd > STDERR_FILENO) close(fd);
        } else if (devnull_out) {
            int fd = open("/dev/null", O_WRONLY);
            if (fd >= 0) {
                (void)dup2(fd, STDOUT_FILENO);
                if (fd > STDERR_FILENO) close(fd);
            }
        }
        if (stderr_path) {
            int fd = open(stderr_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd < 0) _exit(126);
            (void)dup2(fd, STDERR_FILENO);
            if (fd > STDERR_FILENO) close(fd);
        } else if (devnull_out) {
            int fd = open("/dev/null", O_WRONLY);
            if (fd >= 0) {
                (void)dup2(fd, STDERR_FILENO);
                if (fd > STDERR_FILENO) close(fd);
            }
        }
        execvp(argv[idx], &argv[idx]);
        _exit(127);
    }
    (void)setpgid(pid, pid);

    if (secs <= 0.0) {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            /* retry */
        }
        return decode_wait_status(status);
    }

    double t0 = now_monotonic();
    int status = 0;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            return decode_wait_status(status);
        }
        if (w < 0 && errno != EINTR) {
            return 1;
        }
        if ((now_monotonic() - t0) >= secs) {
            kill_pgrp_and_wait(pid);
            return timeout_rc;
        }
        sleep_ms(5);
    }
}
