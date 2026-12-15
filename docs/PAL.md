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

### 3.2 Clocks & Sleep

```asm
.proc extern @__pir_os_clock_wall_ns () : i64, cc "c"
.proc extern @__pir_os_clock_mono_ns () : i64, cc "c"
.proc extern @__pir_os_sleep_ns (%ns: i64) : void, cc "c"
```

* `__pir_os_clock_wall_ns`: Nanoseconds since Unix epoch (`1970-01-01T00:00:00Z`).
* `__pir_os_clock_mono_ns`: Monotonic clock in nanoseconds (arbitrary origin, never decreases).
* `__pir_os_sleep_ns`: Sleeps the calling thread for at least `%ns` nanoseconds (no-op if `%ns <= 0`).

### 3.3 Files, Filesystem, Environment & Process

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
.proc extern @__pir_os_path_exists (%path: ptr) : i32, cc "c"
.proc extern @__pir_os_mkdir_p (%path: ptr) : i32, cc "c"
.proc extern @__pir_os_path_unlink (%path: ptr) : i32, cc "c"
.proc extern @__pir_os_temp_open (%out_path: ptr, %out_cap: i64) : i32, cc "c"
.proc extern @__pir_os_getcwd (%out_buf: ptr, %out_cap: i64) : i32, cc "c"
.proc extern @__pir_os_getenv (%name: ptr, %out_buf: ptr, %out_cap: i64) : i64, cc "c"
.proc extern @__pir_os_spawn (%prog: ptr, %argv: ptr) : i32, cc "c"
.proc extern @__pir_os_atexit (%fn: ptr) : i32, cc "c"
.proc extern @__pir_os_exit (%code: i32) : void, cc "c", noreturn
.proc extern @__pir_os_abort () : void, cc "c", noreturn
```

* All paths and environment variable names are NUL-terminated UTF-8 strings.
* `__pir_os_fd_open` returns a non-negative descriptor or a negative `PIR_ERR_*` code.
* `__pir_os_fd_read` / `__pir_os_fd_write` return bytes transferred (`>= 0`, `0` on EOF for read) or negative `PIR_ERR_*`.
* `__pir_os_fd_isatty` returns `1` if `%fd` refers to a terminal, `0` otherwise.
* `__pir_os_path_exists` returns `0` if `%path` does not exist (or is `null`/empty), `1` if it exists and is not a directory, or `2` if it is a directory.
* `__pir_os_mkdir_p` recursively creates `%path` and any missing parent directories, returning `PIR_OK` (`0`) or negative `PIR_ERR_*`.
* `__pir_os_temp_open` creates and opens a unique temporary file (`RDWR`), writes its NUL-terminated path into `%out_path` (which must be non-null with sufficient `%out_cap`, returning `PIR_ERR_INVAL` or `PIR_ERR_RANGE` otherwise), and returns the open fd or negative `PIR_ERR_*`.
* `__pir_os_getcwd` writes the NUL-terminated current working directory into `%out_buf` (up to `%out_cap` bytes) and returns its byte length (excluding NUL) or negative `PIR_ERR_*` (`PIR_ERR_RANGE` if `%out_cap` is too small).
* `__pir_os_getenv` returns the full byte length (excluding NUL) of `%name`'s value, or `PIR_ERR_NOENT` if unset; if `%out_buf` is non-null and `%out_cap > 0`, it copies up to `%out_cap - 1` bytes plus a NUL terminator (truncating if longer; pass `null`/`0` to query length).
* `__pir_os_spawn` executes `%prog` with a NULL-terminated `ptr` array `%argv` (`const char *const *`), waits for completion, and returns the child exit status (`>= 0`, or `128 + sig` on POSIX signal termination) or negative `PIR_ERR_*`.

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

* **Hosted POSIX (`pir_os_posix.c` — Linux, macOS, FreeBSD, OpenBSD, NetBSD, DragonFly BSD):** Full implementation over POSIX APIs + `pthreads` (alternate-stack signal overflow guard supported on macOS and Linux for `aarch64`/`x86_64`).
* **Hosted Windows (`pir_os_win32.c` — Win64 x86-64 / ARM64):** Full implementation over Win32/CRT APIs (`malloc`/`realloc`/`free`, `_open`/`_read`/`_write`, `CRITICAL_SECTION`, `CONDITION_VARIABLE`, `CreateThread`, `FlsAlloc`, `SetThreadStackGuarantee`).
* **Freestanding / Bare-Metal (`pir_os_bare.c`):** Provides heap allocation (bump/arena), stdout/stderr UART output, and deterministic single-threaded stubs (clocks return `0`, mutex/cond ops succeed as no-ops, and unsupported filesystem/process/thread calls return `PIR_ERR_GENERIC`, `0`, or `PIR_ERR_NOENT`).
* **LIR Interpreter (`pirc --interp`):** Provides deterministic host shims in `src/interp/runtime_shims.c` for differential testing of PAL-based runtimes.
