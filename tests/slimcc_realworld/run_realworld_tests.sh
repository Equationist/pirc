#!/usr/bin/env bash
# Real-world usability regression tests for slimcc-pir:
#   - macOS SDK header fixes (TargetConditionals.h, _OSByteOrder.h, sys/cdefs.h)
#   - GNU extern inline (__gnu_inline__) linkage
#   - Driver compatibility (-Wl,..., -Xlinker, -arch, -dynamiclib/-shared,
#     -install_name, -flat_namespace/-undefined, -flto*, .s/.S assembly files)
#   - C-level -O2 loop-rotation SSA dominance regression
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SLIMCC="${SLIMCC:-$ROOT/frontends/slimcc-pir/slimcc-pir}"
PIRC="${PIRC:-$ROOT/build/pirc}"
export PIRC

TMP="$(mktemp -d "${TMPDIR:-/tmp}/slimcc_realworld.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0

ok()   { PASS=$((PASS + 1)); echo "  PASS: $1"; }
fail() { FAIL=$((FAIL + 1)); echo "  FAIL: $1"; }

run_compile_exec() {
    local name="$1"; shift
    local bin="$TMP/$name.bin"
    if "$SLIMCC" "$@" -o "$bin" 2>"$TMP/$name.err"; then
        if "$bin" 2>>"$TMP/$name.err"; then
            ok "$name"
        else
            fail "$name (runtime exit $?): $(head -n 3 "$TMP/$name.err")"
        fi
    else
        fail "$name (compile/link): $(head -n 5 "$TMP/$name.err")"
    fi
}

echo "[slimcc-realworld] Testing macOS SDK headers (default + strict ISO modes)..."

cat << 'EOF' > "$TMP/sdk_headers.c"
#include <TargetConditionals.h>
#include <arpa/inet.h>
#include <signal.h>
#include <sys/select.h>
#include <os/lock.h>
#include <mach/mach_time.h>

#ifdef __GNUC__
#error "__GNUC__ leaked out of macOS platform_fix headers!"
#endif

static volatile uint16_t v16 = 0x1234;
static volatile uint32_t v32 = 0x12345678u;

int main(void) {
#if !TARGET_OS_OSX
    return 1;
#endif
#if defined(__arm64__) && !TARGET_CPU_ARM64
    return 2;
#endif
#if defined(__x86_64__) && !TARGET_CPU_X86_64
    return 3;
#endif
    if (ntohs(htons(0x1234)) != 0x1234) return 4;
    if (ntohs(htons(v16)) != 0x1234) return 5;
    if (ntohl(htonl(0x12345678u)) != 0x12345678u) return 6;
    if (ntohl(htonl(v32)) != 0x12345678u) return 7;
    if (htons(0x1234) != 0x3412) return 8;

    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGINT);
    if (!sigismember(&ss, SIGINT)) return 9;
    sigdelset(&ss, SIGINT);
    if (sigismember(&ss, SIGINT)) return 10;

    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(3, &fds);
    if (!FD_ISSET(3, &fds)) return 11;
    FD_CLR(3, &fds);
    if (FD_ISSET(3, &fds)) return 12;

    os_unfair_lock lk = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock_lock(&lk);
    os_unfair_lock_unlock(&lk);

    if (mach_absolute_time() == 0) return 13;
    return 0;
}
EOF

run_compile_exec "sdk_headers_default" -O2 "$TMP/sdk_headers.c"
run_compile_exec "sdk_headers_c99"     -O2 -std=c99 "$TMP/sdk_headers.c"
run_compile_exec "sdk_headers_c17"     -O2 -std=c17 "$TMP/sdk_headers.c"
run_compile_exec "sdk_headers_x86_64"  -O2 -arch x86_64 "$TMP/sdk_headers.c"

echo "[slimcc-realworld] Testing extern inline __attribute__((__gnu_inline__))..."

cat << 'EOF' > "$TMP/gnu_inline.h"
extern __inline __attribute__((__gnu_inline__)) int gi_add1(int x) {
    return x + 1;
}
EOF
cat << 'EOF' > "$TMP/gnu_inline_a.c"
#include "gnu_inline.h"
int call_from_a(int x) { return gi_add1(x); }
EOF
cat << 'EOF' > "$TMP/gnu_inline_b.c"
#include "gnu_inline.h"
int call_from_a(int x);
int main(void) {
    return (gi_add1(20) == 21 && call_from_a(41) == 42) ? 0 : 1;
}
EOF
run_compile_exec "gnu_inline_multi_tu" -O2 -I"$TMP" "$TMP/gnu_inline_a.c" "$TMP/gnu_inline_b.c"

cat << 'EOF' > "$TMP/gnu_inline_override.c"
#include "gnu_inline.h"
int gi_add1(int x) { return x + 10; }
int main(void) { return gi_add1(32) == 42 ? 0 : 1; }
EOF
run_compile_exec "gnu_inline_override" -O2 -I"$TMP" "$TMP/gnu_inline_override.c"

echo "[slimcc-realworld] Testing driver flags (-Wl,, -Xlinker, -arch, -dynamiclib, -shared, -flto, .s/.S)..."

cat << 'EOF' > "$TMP/simple.c"
int main(void) { return 0; }
EOF

run_compile_exec "driver_wl_flags" \
    -O2 -Wl,-search_paths_first -Wl,-dead_strip -Wl,-rpath,/tmp \
    -Xlinker -headerpad_max_install_names \
    -mmacosx-version-min=14.0 -flto=auto -ffat-lto-objects \
    -fdiagnostics-color=always -fstack-protector-strong \
    -fno-semantic-interposition -flat_namespace -undefined warning \
    "$TMP/simple.c"

run_compile_exec "driver_opt_levels_Og"    -Og    "$TMP/simple.c"
run_compile_exec "driver_opt_levels_Ofast" -Ofast "$TMP/simple.c"

# Shared library (-dynamiclib + -install_name + -compatibility_version + -current_version)
cat << 'EOF' > "$TMP/mylib.c"
int mylib_mul(int a, int b) { return a * b; }
EOF
cat << 'EOF' > "$TMP/mylib_use.c"
int mylib_mul(int a, int b);
int main(void) { return mylib_mul(6, 7) == 42 ? 0 : 1; }
EOF
if "$SLIMCC" -O2 -fPIC -c "$TMP/mylib.c" -o "$TMP/mylib.o" 2>"$TMP/dylib.err" && \
   "$SLIMCC" -dynamiclib -install_name "@rpath/libmylib.1.dylib" \
       -compatibility_version 1.0 -current_version 1.0.0 \
       "$TMP/mylib.o" -o "$TMP/libmylib.1.dylib" 2>>"$TMP/dylib.err" && \
   "$SLIMCC" -O2 "$TMP/mylib_use.c" "$TMP/libmylib.1.dylib" \
       -Wl,-rpath,"$TMP" -o "$TMP/mylib_use" 2>>"$TMP/dylib.err" && \
   "$TMP/mylib_use" 2>>"$TMP/dylib.err"; then
    ok "driver_dynamiclib_install_name"
else
    fail "driver_dynamiclib_install_name: $(head -n 5 "$TMP/dylib.err")"
fi

if "$SLIMCC" -shared "$TMP/mylib.o" -o "$TMP/libmylib.so" 2>"$TMP/so.err" && \
   file "$TMP/libmylib.so" | grep -q "dynamically linked shared library"; then
    ok "driver_shared_library"
else
    fail "driver_shared_library: $(head -n 5 "$TMP/so.err")"
fi

# .S assembly file with preprocessor macro + .s assembly file
cat << 'EOF' > "$TMP/asm_helper.S"
#if defined(__aarch64__)
.text
.globl _asm_val
_asm_val:
    mov w0, #ASM_CONST
    ret
#endif
EOF
cat << 'EOF' > "$TMP/asm_main.c"
int asm_val(void);
int main(void) { return asm_val() == 42 ? 0 : 1; }
EOF
if "$SLIMCC" -c -DASM_CONST=42 "$TMP/asm_helper.S" -o "$TMP/asm_helper.o" 2>"$TMP/asm.err" && \
   test -f "$TMP/asm_helper.o" && \
   "$SLIMCC" -O2 "$TMP/asm_main.c" "$TMP/asm_helper.o" -o "$TMP/asm_bin" 2>>"$TMP/asm.err" && \
   "$TMP/asm_bin" 2>>"$TMP/asm.err"; then
    ok "driver_asm_S_compile_and_link"
else
    fail "driver_asm_S_compile_and_link: $(head -n 5 "$TMP/asm.err")"
fi

# Empty/guarded .S file (like zstd's huf_decompress_amd64.S on arm64)
cat << 'EOF' > "$TMP/x86_only.S"
#if defined(__x86_64__)
.text
.globl _x86_only_fn
_x86_only_fn:
    ret
#endif
EOF
if "$SLIMCC" -c "$TMP/x86_only.S" -o "$TMP/x86_only.o" 2>"$TMP/asm2.err" && \
   test -f "$TMP/x86_only.o"; then
    ok "driver_asm_S_empty_arch_guard"
else
    fail "driver_asm_S_empty_arch_guard: $(head -n 5 "$TMP/asm2.err")"
fi

echo "[slimcc-realworld] Testing -O2 loop-rotation SSA dominance C regression..."

cat << 'EOF' > "$TMP/loop_rot_dom.c"
#include <stddef.h>

/* Mirrors the loop-with-early-break pattern from hiredis/sds.c & SQLite
 * where header IV/load escapes to a merge block not dominated by the
 * normal loop exit. */
__attribute__((noinline))
int scan_until(const char *s, size_t n, char stop) {
    size_t i = 0;
    int found = 0;
    while (i < n) {
        char c = s[i];
        if (c == stop) {
            found = 1;
            break;
        }
        if (c == '!') {
            found = 2;
            break;
        }
        i++;
    }
    return (int)i * 10 + found;
}

int main(void) {
    if (scan_until("abcdef", 6, 'd') != 31) return 1;
    if (scan_until("ab!def", 6, 'z') != 22) return 2;
    if (scan_until("abcdef", 6, 'z') != 60) return 3;
    if (scan_until("", 0, 'a') != 0) return 4;
    return 0;
}
EOF
run_compile_exec "loop_rot_dom_O0" -O0 "$TMP/loop_rot_dom.c"
run_compile_exec "loop_rot_dom_O1" -O1 "$TMP/loop_rot_dom.c"
run_compile_exec "loop_rot_dom_O2" -O2 "$TMP/loop_rot_dom.c"

echo ""
echo "[slimcc-realworld] Summary: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
