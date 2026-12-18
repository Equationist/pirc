# PIR Platform Abstraction Layer (PAL) — Companion Specification

**Version:** 1.0.0  
**Reference Header:** `runtime/pir_os.h`  
**Implementations:** `runtime/pir_os_posix.c`, `runtime/pir_os_win32.c`, `runtime/pir_os_bare.c`, `src/interp/runtime_shims.c`

---

## 1. Purpose & Design Rules

The **PIR Platform Abstraction Layer (PAL)** is an optional, frontend- and architecture-independent OS ABI (`__pir_os_*`) designed so language runtimes (such as Ada, Zig, Rust, or custom language standard libraries) can be written once in portable PIR without depending on OS C headers, struct layouts, or `errno` conventions.

Core PIR ([`docs/PIR.md`](./PIR.md)) does **not** require PAL; freestanding and C-linked programs may omit it completely. When linked (or executed under `pirc --interp`), PAL obeys five strict ABI invariants:

1. **Zero OS structs or header constants cross the boundary:** No `struct stat`, `pthread_mutex_t`, `struct timespec`, or OS-specific `O_*` flags appear in signatures.
2. **Fixed-width PIR scalar types only:** Every symbol uses `cc "c"` with `i32`, `i64`, `ptr`, and `void` only (no structs, `size_t`, `long`, or varargs).
3. **Opaque heap handles:** Mutexes, condition variables, threads, TLS keys, and stack-guard tokens are opaque `ptr` values (`null` on allocation/creation failure).
4. **Canonical units:** All durations and timestamps are signed `i64` **nanoseconds**; all byte counts and file offsets are signed `i64` **bytes**.
5. **Canonical flags and negative error codes:** Open flags, seek origins, standard descriptors, and return status codes use the fixed constants defined in §2.

---

## 2. Canonical Constants

### 2.1 File Open Flags (Bitmask, `i32`)

| Constant | Value | Meaning |
| :--- | :---: | :--- |
| `PIR_O_RDONLY` | `1` | Open for reading only |
| `PIR_O_WRONLY` | `2` | Open for writing only |
| `PIR_O_RDWR` | `4` | Open for reading and writing |
| `PIR_O_CREAT` | `8` | Create file if it does not exist |
| `PIR_O_TRUNC` | `16` | Truncate existing file to 0 bytes |
| `PIR_O_APPEND` | `32` | Append writes to end of file |
| `PIR_O_EXCL` | `64` | With `PIR_O_CREAT`, fail with `PIR_ERR_EXIST` if file exists |

### 2.2 Seek Origins (`i32`)

| Constant | Value | Meaning |
| :--- | :---: | :--- |
| `PIR_SEEK_SET` | `0` | Offset from beginning of file |
| `PIR_SEEK_CUR` | `1` | Offset from current file position |
| `PIR_SEEK_END` | `2` | Offset from end of file |

### 2.3 Standard File Descriptors (`i32`)

| Constant | Value | Meaning |
| :--- | :---: | :--- |
| `PIR_FD_STDIN` | `0` | Standard input |
| `PIR_FD_STDOUT` | `1` | Standard output |
| `PIR_FD_STDERR` | `2` | Standard error |

### 2.4 Error Codes (`i32` / `i64`)

Non-negative return values (`>= 0`) indicate success (or a valid fd / byte count / offset). Negative values indicate failure:

| Constant | Value | Meaning |
| :--- | :---: | :--- |
| `PIR_OK` | `0` | Success |
| `PIR_ERR_GENERIC` | `-1` | Unclassified OS error / unsupported on platform |
| `PIR_ERR_NOENT` | `-2` | No such file or directory |
| `PIR_ERR_EXIST` | `-3` | File already exists |
| `PIR_ERR_ACCES` | `-4` | Permission denied |
| `PIR_ERR_ISDIR` | `-5` | Target is a directory |
| `PIR_ERR_TIMEDOUT` | `-6` | Timed wait expired |
| `PIR_ERR_NOMEM` | `-7` | Out of memory |
| `PIR_ERR_INVAL` | `-8` | Invalid argument |
| `PIR_ERR_INTR` | `-9` | Interrupted by signal |
| `PIR_ERR_RANGE` | `-10` | Buffer too small / value out of range |

### 2.5 File Kinds (`i32`)

| Constant | Value | Meaning |
| :--- | :---: | :--- |
| `PIR_FILE_NONE` | `0` | No entry / unknown |
| `PIR_FILE_REG` | `1` | Regular file |
| `PIR_FILE_DIR` | `2` | Directory |
| `PIR_FILE_LINK` | `3` | Symbolic link / reparse point |
| `PIR_FILE_OTHER` | `4` | Pipe, device, socket, or other special file |

### 2.6 Access Check Masks (Bitmask, `i32`)

| Constant | Value | Meaning |
| :--- | :---: | :--- |
| `PIR_ACCESS_EXISTS` | `0` | Existence check only |
| `PIR_ACCESS_X` | `1` | Executable / searchable |
| `PIR_ACCESS_W` | `2` | Writable |
| `PIR_ACCESS_R` | `4` | Readable |

### 2.7 Subprocess Spawn Flags (Bitmask, `i32`)

| Constant | Value | Meaning |
| :--- | :---: | :--- |
| `PIR_PROC_SEARCH_PATH` | `1` | Search `PATH` for `prog` |
| `PIR_PROC_CAPTURE_OUT` | `2` | Capture child stdout for `__pir_os_proc_read` |
| `PIR_PROC_CAPTURE_ERR` | `4` | Capture child stderr (merged with stdout when `PIR_PROC_CAPTURE_OUT` is also set) |

---

## 3. Procedure Reference (`cc "c"`)

### 3.1 Heap Memory

```asm
.proc extern @__pir_os_alloc (%size: i64) : ptr, cc "c"
.proc extern @__pir_os_calloc (%count: i64, %size: i64) : ptr, cc "c"
.proc extern @__pir_os_realloc (%ptr: ptr, %new_size: i64) : ptr, cc "c"
.proc extern @__pir_os_free (%ptr: ptr) : void, cc "c"
```

* Allocations return suitably aligned memory (at least `max_align_t`) or `null` on failure.
* `__pir_os_free(null)` is a safe no-op.

### 3.2 Clocks, Sleep & Calendar Time

```asm
.proc extern @__pir_os_clock_wall_ns () : i64, cc "c"
.proc extern @__pir_os_clock_mono_ns () : i64, cc "c"
.proc extern @__pir_os_sleep_ns (%ns: i64) : void, cc "c"
.proc extern @__pir_os_local_time_fields (%wall_ns: i64, %out_8: ptr) : i32, cc "c"
```

* `__pir_os_clock_wall_ns`: Nanoseconds since Unix epoch (`1970-01-01T00:00:00Z`).
* `__pir_os_clock_mono_ns`: Monotonic clock in nanoseconds (arbitrary origin, never decreases).
* `__pir_os_sleep_ns`: Sleeps the calling thread for at least `%ns` nanoseconds (no-op if `%ns <= 0`).
* `__pir_os_local_time_fields`: Decomposes `%wall_ns` (nanoseconds since Unix epoch) into 8 local-time `i32` fields in `%out_8`: `[year, month (1..12), day (1..31), hour (0..23), min (0..59), sec (0..59), msec (0..999), wday (0=Sun..6=Sat)]`. Returns `PIR_OK` or negative `PIR_ERR_*`.

### 3.3 Files, Filesystem, Directory Enumeration, Environment, Process & Entropy

```asm
.proc extern @__pir_os_fd_open (%path: ptr, %flags: i32, %mode: i32) : i32, cc "c"
.proc extern @__pir_os_fd_close (%fd: i32) : i32, cc "c"
.proc extern @__pir_os_fd_read (%fd: i32, %buf: ptr, %len: i64) : i64, cc "c"
.proc extern @__pir_os_fd_write (%fd: i32, %buf: ptr, %len: i64) : i64, cc "c"
.proc extern @__pir_os_fd_seek (%fd: i32, %offset: i64, %whence: i32) : i64, cc "c"
.proc extern @__pir_os_fd_size (%fd: i32) : i64, cc "c"
.proc extern @__pir_os_fd_truncate (%fd: i32, %size: i64) : i32, cc "c"
.proc extern @__pir_os_fd_flush (%fd: i32) : i32, cc "c"
.proc extern @__pir_os_fd_isatty (%fd: i32) : i32, cc "c"
.proc extern @__pir_os_fd_stat (%fd: i32, %out_kind: ptr, %out_mode: ptr, %out_size: ptr, %out_mtime_ns: ptr) : i32, cc "c"
.proc extern @__pir_os_fd_poll_read (%fd: i32, %timeout_ns: i64) : i32, cc "c"

.proc extern @__pir_os_path_exists (%path: ptr) : i32, cc "c"
.proc extern @__pir_os_path_stat (%path: ptr, %follow_links: i32, %out_kind: ptr, %out_mode: ptr, %out_size: ptr, %out_mtime_ns: ptr) : i32, cc "c"
.proc extern @__pir_os_path_rename (%old_path: ptr, %new_path: ptr) : i32, cc "c"
.proc extern @__pir_os_path_chmod (%path: ptr, %mode: i32) : i32, cc "c"
.proc extern @__pir_os_path_access (%path: ptr, %mode_mask: i32) : i32, cc "c"
.proc extern @__pir_os_path_unlink (%path: ptr) : i32, cc "c"
.proc extern @__pir_os_mkdir (%path: ptr, %mode: i32) : i32, cc "c"
.proc extern @__pir_os_mkdir_p (%path: ptr) : i32, cc "c"
.proc extern @__pir_os_rmdir (%path: ptr) : i32, cc "c"
.proc extern @__pir_os_chdir (%path: ptr) : i32, cc "c"
.proc extern @__pir_os_realpath (%path: ptr, %out_buf: ptr, %out_cap: i64) : i64, cc "c"
.proc extern @__pir_os_readlink (%path: ptr, %out_buf: ptr, %out_cap: i64) : i64, cc "c"
.proc extern @__pir_os_temp_dir (%out_buf: ptr, %out_cap: i64) : i64, cc "c"
.proc extern @__pir_os_temp_open (%out_path: ptr, %out_cap: i64) : i32, cc "c"
.proc extern @__pir_os_mkdtemp (%prefix: ptr, %out_path: ptr, %out_cap: i64) : i32, cc "c"
.proc extern @__pir_os_getcwd (%out_buf: ptr, %out_cap: i64) : i32, cc "c"

.proc extern @__pir_os_dir_open (%path: ptr) : ptr, cc "c"
.proc extern @__pir_os_dir_next (%dir: ptr, %out_name: ptr, %out_cap: i64, %out_kind: ptr) : i64, cc "c"
.proc extern @__pir_os_dir_close (%dir: ptr) : i32, cc "c"

.proc extern @__pir_os_getenv (%name: ptr, %out_buf: ptr, %out_cap: i64) : i64, cc "c"
.proc extern @__pir_os_setenv (%name: ptr, %value: ptr, %overwrite: i32) : i32, cc "c"
.proc extern @__pir_os_unsetenv (%name: ptr) : i32, cc "c"
.proc extern @__pir_os_env_get_all (%out_buf: ptr, %out_cap: i64) : i64, cc "c"
.proc extern @__pir_os_exe_path (%out_buf: ptr, %out_cap: i64) : i64, cc "c"

.proc extern @__pir_os_getpid () : i32, cc "c"
.proc extern @__pir_os_shell (%cmd: ptr) : i32, cc "c"
.proc extern @__pir_os_spawn (%prog: ptr, %argv: ptr) : i32, cc "c"
.proc extern @__pir_os_spawn_redir (%prog: ptr, %argv: ptr, %in_fd: i32, %out_fd: i32, %err_fd: i32) : i32, cc "c"
.proc extern @__pir_os_proc_spawn (%prog: ptr, %argv: ptr, %flags: i32) : ptr, cc "c"
.proc extern @__pir_os_proc_read (%proc: ptr, %buf: ptr, %len: i64) : i64, cc "c"
.proc extern @__pir_os_proc_poll (%proc: ptr, %out_exit_code: ptr) : i32, cc "c"
.proc extern @__pir_os_proc_wait (%proc: ptr) : i32, cc "c"
.proc extern @__pir_os_proc_free (%proc: ptr) : void, cc "c"

.proc extern @__pir_os_random_bytes (%buf: ptr, %len: i64) : i32, cc "c"
.proc extern @__pir_os_atexit (%fn: ptr) : i32, cc "c"
.proc extern @__pir_os_exit (%code: i32) : void, cc "c", noreturn
.proc extern @__pir_os_abort () : void, cc "c", noreturn
```

* All paths and environment variable names are NUL-terminated UTF-8 strings.
* `__pir_os_fd_open` returns a non-negative descriptor or a negative `PIR_ERR_*` code.
* `__pir_os_fd_read` / `__pir_os_fd_write` return bytes transferred (`>= 0`, `0` on EOF for read) or negative `PIR_ERR_*`.
* `__pir_os_fd_isatty` returns `1` if `%fd` refers to a terminal, `0` otherwise.
* `__pir_os_fd_stat` / `__pir_os_path_stat` inspect metadata (`%out_kind`: `PIR_FILE_*`, `%out_mode`: POSIX permission bits, `%out_size`: `i64` bytes, `%out_mtime_ns`: `i64` ns since Unix epoch). Any output pointer may be `null`. `__pir_os_path_stat` follows symlinks when `%follow_links != 0` and inspects the link itself when `0`.
* `__pir_os_fd_poll_read` polls `%fd` for readability/EOF up to `%timeout_ns` (`< 0` blocks indefinitely, `0` polls without blocking); returns `1` if readable/EOF, `0` on timeout/not ready, or negative `PIR_ERR_*`.
* `__pir_os_path_exists` returns `0` if `%path` does not exist (or is `null`/empty), `1` if it exists and is not a directory, or `2` if it is a directory.
* `__pir_os_path_rename` renames/moves `%old_path` to `%new_path` (replacing an existing destination file where supported); returns `PIR_OK` or negative `PIR_ERR_*`.
* `__pir_os_path_chmod` updates permissions on `%path`; returns `PIR_OK` or negative `PIR_ERR_*`.
* `__pir_os_path_access` checks access bits (`PIR_ACCESS_*`) on `%path`; returns `PIR_OK` or negative `PIR_ERR_*`.
* `__pir_os_mkdir` creates a single directory level (`%mode <= 0` defaults to `0755`), failing with `PIR_ERR_EXIST` if it already exists.
* `__pir_os_mkdir_p` recursively creates `%path` and any missing parent directories, returning `PIR_OK` (`0`) or negative `PIR_ERR_*`.
* `__pir_os_rmdir` removes an empty directory; `__pir_os_chdir` changes the process working directory.
* `__pir_os_realpath`, `__pir_os_readlink`, `__pir_os_temp_dir`, and `__pir_os_exe_path` all return the full byte length (excluding NUL) or negative `PIR_ERR_*`; if `%out_buf` is non-null and `%out_cap > 0`, they copy up to `%out_cap - 1` bytes plus a NUL terminator (pass `null`/`0` to query length).
* `__pir_os_temp_open` creates and opens a unique temporary file (`RDWR`), writes its NUL-terminated path into `%out_path` (which must be non-null with sufficient `%out_cap`, returning `PIR_ERR_INVAL` or `PIR_ERR_RANGE` otherwise), and returns the open fd or negative `PIR_ERR_*`.
* `__pir_os_mkdtemp` creates a unique temporary directory (using `%prefix` directly if it contains a path separator, or inside the system temp directory otherwise; `null`/empty defaults to `"pir_tmp_"`), writes its NUL-terminated path into `%out_path`, and returns `PIR_OK` or negative `PIR_ERR_*` (`PIR_ERR_RANGE` if `%out_cap` is too small).
* `__pir_os_getcwd` writes the NUL-terminated current working directory into `%out_buf` (up to `%out_cap` bytes) and returns its byte length (excluding NUL) or negative `PIR_ERR_*` (`PIR_ERR_RANGE` if `%out_cap` is too small).
* `__pir_os_dir_open` / `__pir_os_dir_next` / `__pir_os_dir_close` enumerate directory entries using an opaque `ptr` handle (`null` on open failure). `__pir_os_dir_next` skips `"."` and `".."`, writes up to `%out_cap - 1` bytes + NUL into `%out_name` (if non-null and `%out_cap > 0`), writes `*out_kind` (`PIR_FILE_*`) if non-null, and returns the entry name's full byte length (`> 0`), `0` at end of directory, or negative `PIR_ERR_*`.
* `__pir_os_getenv` returns the full byte length (excluding NUL) of `%name`'s value, or `PIR_ERR_NOENT` if unset; if `%out_buf` is non-null and `%out_cap > 0`, it copies up to `%out_cap - 1` bytes plus a NUL terminator (truncating if longer; pass `null`/`0` to query length).
* `__pir_os_setenv` sets `%name` to `%value` (preserving an existing value when `%overwrite == 0`); `__pir_os_unsetenv` removes `%name`.
* `__pir_os_env_get_all` writes complete `KEY=VAL\0` entries followed by a final `\0` terminator into `%out_buf` (up to `%out_cap` bytes) and returns the total byte length of all `KEY=VAL\0` entries excluding the final `\0` (or negative `PIR_ERR_*`).
* `__pir_os_getpid` returns the current process identifier (`0` on freestanding targets).
* `__pir_os_shell` executes `%cmd` via the platform command shell (`/bin/sh -c` on POSIX, `%COMSPEC% /c` on Windows), returning the exit status (`>= 0`, or `128 + sig` on POSIX signal termination) or negative `PIR_ERR_*`.
* `__pir_os_spawn` executes `%prog` with a NULL-terminated `ptr` array `%argv` (`const char *const *`), waits for completion, and returns the child exit status (`>= 0`, or `128 + sig` on POSIX signal termination) or negative `PIR_ERR_*`.
* `__pir_os_spawn_redir` is like `__pir_os_spawn` with optional stdin/stdout/stderr redirection (`-1` inherits the parent's descriptor).
* `__pir_os_proc_spawn` starts an asynchronous child process controlled by `PIR_PROC_*` flags and returns an opaque `ptr` handle (`null` on failure). `__pir_os_proc_read` reads captured pipe output (`> 0` bytes, `0` on EOF or no pipe, `< 0` on error). `__pir_os_proc_poll` performs a non-blocking status check (`1` if still running, `0` if exited with optional `*out_exit_code`, `< 0` on error). `__pir_os_proc_wait` blocks until exit and returns the exit code (`>= 0` or `< 0`). `__pir_os_proc_free` closes any pipe and releases the handle (`null` is a safe no-op).
* `__pir_os_random_bytes` fills `%len` bytes of `%buf` with cryptographically strong OS entropy (`arc4random_buf` / `/dev/urandom` on POSIX, `BCryptGenRandom` / `RtlGenRandom` on Windows), returning `PIR_OK` or negative `PIR_ERR_*`.

### 3.4 Threads, Synchronization & Dynamic TLS

```asm
.proc extern @__pir_os_mutex_new (%recursive: i32) : ptr, cc "c"
.proc extern @__pir_os_mutex_free (%mtx: ptr) : void, cc "c"
.proc extern @__pir_os_mutex_lock (%mtx: ptr) : void, cc "c"
.proc extern @__pir_os_mutex_trylock (%mtx: ptr) : i32, cc "c"
.proc extern @__pir_os_mutex_unlock (%mtx: ptr) : void, cc "c"

.proc extern @__pir_os_cond_new () : ptr, cc "c"
.proc extern @__pir_os_cond_free (%cv: ptr) : void, cc "c"
.proc extern @__pir_os_cond_wait (%cv: ptr, %mtx: ptr) : void, cc "c"
.proc extern @__pir_os_cond_timedwait_ns (%cv: ptr, %mtx: ptr, %rel_ns: i64) : i32, cc "c"
.proc extern @__pir_os_cond_signal (%cv: ptr) : void, cc "c"
.proc extern @__pir_os_cond_broadcast (%cv: ptr) : void, cc "c"

.proc extern @__pir_os_thread_spawn (%fn: ptr, %arg: ptr, %stack_size: i64, %priority: i32) : ptr, cc "c"
.proc extern @__pir_os_thread_join (%thr: ptr) : i32, cc "c"
.proc extern @__pir_os_thread_detach (%thr: ptr) : i32, cc "c"
.proc extern @__pir_os_thread_yield () : void, cc "c"
.proc extern @__pir_os_thread_exit () : void, cc "c", noreturn
.proc extern @__pir_os_thread_set_prio (%prio: i32) : i32, cc "c"
.proc extern @__pir_os_thread_prio_push (%prio: i32) : i64, cc "c"
.proc extern @__pir_os_thread_prio_pop (%token: i64) : void, cc "c"

.proc extern @__pir_os_tls_key_new (%dtor: ptr) : ptr, cc "c"
.proc extern @__pir_os_tls_key_set (%key: ptr, %val: ptr) : void, cc "c"
.proc extern @__pir_os_tls_key_get (%key: ptr) : ptr, cc "c"
```

* `__pir_os_mutex_trylock` returns `PIR_OK` (`0`) if acquired, or a negative `PIR_ERR_*` code (`PIR_ERR_GENERIC` if already locked, `PIR_ERR_INVAL` if `%mtx` is `null`).
* `__pir_os_cond_timedwait_ns` waits up to `%rel_ns` relative nanoseconds; returns `PIR_OK` (`0`) on wakeup or `PIR_ERR_TIMEDOUT` (`-6`) on timeout.
* `__pir_os_thread_spawn` starts `%fn(%arg)` (`.sig @ThrFn (ptr) : void, cc "c"`); `%stack_size <= 0` uses the OS default stack size; `%priority < 0` uses the OS default priority while non-negative values map onto the platform priority range (same convention for `__pir_os_thread_set_prio`).
* `__pir_os_thread_prio_push` / `pop` support scoped priority ceiling / elevation protocols (returning an opaque `i64` token to restore on pop).

### 3.5 Faults & Stack Overflow Guards

```asm
.proc extern @__pir_os_set_stack_overflow_tag (%exc_tag: ptr) : void, cc "c"
.proc extern @__pir_os_stack_guard_install () : ptr, cc "c"
.proc extern @__pir_os_stack_guard_uninstall (%token: ptr) : void, cc "c"
```

* Allows language runtimes (e.g., Ada `STORAGE_ERROR`) to register an alternate signal stack / guard handler that unwinds via `@__pir_unwind_resume(%exc_tag)` upon stack overflow.

---

## 4. Platform Conformance Profiles

* **Hosted POSIX (`pir_os_posix.c` — Linux, macOS, FreeBSD, OpenBSD, NetBSD, DragonFly BSD):** Full implementation over POSIX APIs + `pthreads` (alternate-stack signal overflow guard supported on macOS and Linux for `aarch64`/`x86_64`), plus weak `__pir_rt_early_init()` constructor hook.
* **Hosted Windows (`pir_os_win32.c` — Win64 x86-64 / ARM64):** Full implementation over Win32/CRT APIs (`malloc`/`realloc`/`free`, `_open`/`_read`/`_write`, `GetFileAttributesExA`, `MoveFileExA`, `FindFirstFileA`, `CreateProcessA`, `CreatePipe`, `PeekNamedPipe`, `_localtime64_s`, `BCryptGenRandom`/`RtlGenRandom`, `CRITICAL_SECTION`, `CONDITION_VARIABLE`, `CreateThread`, `FlsAlloc`, `SetThreadStackGuarantee`), plus weak `__pir_rt_early_init()` constructor hook.
* **Freestanding / Bare-Metal (`pir_os_bare.c`):** Provides heap allocation (bump/arena), stdout/stderr UART output, and deterministic single-threaded stubs (clocks return `0`, mutex/cond ops succeed as no-ops, and unsupported filesystem/directory/process/entropy/thread calls return `PIR_ERR_GENERIC`, `NULL`, `0`, or `PIR_ERR_NOENT`).
* **LIR Interpreter (`pirc --interp`):** Provides deterministic host shims in `src/interp/runtime_shims.c` for differential testing of PAL-based runtimes.
* **Buffered I/O Helper (`runtime/pir_rt_bufio.h`):** Optional header-only C99 buffered stream layer (`PirBufFile`, `pir_bf_*`) built strictly on `runtime/pir_os.h` with zero `<stdio.h>` or OS header dependencies.
