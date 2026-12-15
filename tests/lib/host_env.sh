# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Shared POSIX-sh host platform and toolchain detection helper for pirc test
# and benchmark runners. Safe to source from both `sh` and `bash`.

PIR_HOST_OS="$(uname -s)"
PIR_HOST_ARCH="$(uname -m)"

case "$PIR_HOST_ARCH" in
    arm64|aarch64) PIR_HOST_ARCH_NORM="aarch64" ;;
    x86_64|amd64)  PIR_HOST_ARCH_NORM="x86_64" ;;
    *)             PIR_HOST_ARCH_NORM="$PIR_HOST_ARCH" ;;
esac

case "$PIR_HOST_OS" in
    Darwin)
        PIR_HOST_TRIPLE="${PIR_HOST_ARCH_NORM}-apple-darwin"
        ;;
    Linux)
        PIR_HOST_TRIPLE="${PIR_HOST_ARCH_NORM}-unknown-linux-gnu"
        ;;
    FreeBSD)
        PIR_HOST_TRIPLE="${PIR_HOST_ARCH_NORM}-unknown-freebsd"
        ;;
    OpenBSD)
        PIR_HOST_TRIPLE="${PIR_HOST_ARCH_NORM}-unknown-openbsd"
        ;;
    NetBSD)
        PIR_HOST_TRIPLE="${PIR_HOST_ARCH_NORM}-unknown-netbsd"
        ;;
    *)
        PIR_HOST_TRIPLE="${PIR_HOST_ARCH_NORM}-unknown-linux-gnu"
        ;;
esac

# pir_has_rosetta: returns 0 iff Apple Silicon Rosetta 2 x86_64 execution works.
pir_has_rosetta() {
    [ "$PIR_HOST_OS" = "Darwin" ] && [ "$PIR_HOST_ARCH_NORM" = "aarch64" ] && \
        arch -x86_64 /usr/bin/true 2>/dev/null
}

# pir_find_tool <cand1> [cand2 ...]
# Prints the first executable candidate (either absolute path or in PATH).
pir_find_tool() {
    for _cand in "$@"; do
        [ -n "$_cand" ] || continue
        case "$_cand" in
            /*)
                if [ -x "$_cand" ]; then
                    printf '%s\n' "$_cand"
                    return 0
                fi
                ;;
            *)
                if command -v "$_cand" >/dev/null 2>&1; then
                    command -v "$_cand"
                    return 0
                fi
                ;;
        esac
    done
    return 1
}

# pir_is_real_gcc <compiler> <want_arch>
# Returns 0 iff <compiler> is genuine GNU GCC (not Apple clang's /usr/bin/gcc shim)
# targeting <want_arch> (e.g., "aarch64", "arm64", or "x86_64"; empty = any).
pir_is_real_gcc() {
    _rg_cc="$1"
    _rg_want="${2:-}"
    [ -n "$_rg_cc" ] || return 1
    case "$_rg_cc" in
        /*) [ -x "$_rg_cc" ] || return 1 ;;
        *)  command -v "$_rg_cc" >/dev/null 2>&1 || return 1 ;;
    esac
    _rg_ver="$("$_rg_cc" --version 2>/dev/null | head -n 1 || true)"
    case "$_rg_ver" in
        *clang*|*LLVM*) return 1 ;;
        *gcc*|*GCC*|*"Free Software Foundation"*) ;;
        *) return 1 ;;
    esac
    if [ -n "$_rg_want" ]; then
        _rg_mach="$("$_rg_cc" -dumpmachine 2>/dev/null || true)"
        case "$_rg_want" in
            arm64|aarch64)
                case "$_rg_mach" in aarch64*|arm64*) return 0 ;; *) return 1 ;; esac ;;
            x86_64|x64|amd64)
                case "$_rg_mach" in x86_64*|amd64*) return 0 ;; *) return 1 ;; esac ;;
            *)
                case "$_rg_mach" in "${_rg_want}"*) return 0 ;; *) return 1 ;; esac ;;
        esac
    fi
    return 0
}

# pir_find_gcc [want_arch]
# Dynamically discovers the newest genuine GNU GCC matching [want_arch]
# without hardcoding compiler version numbers or Cellar paths.
pir_find_gcc() {
    _fg_want="${1:-$PIR_HOST_ARCH_NORM}"
    if pir_is_real_gcc "gcc" "$_fg_want"; then
        command -v gcc
        return 0
    fi
    # Search versioned gcc-<N> binaries (e.g. Homebrew or Debian/Ubuntu) newest-first.
    _fg_best=""
    _fg_best_ver=-1
    for _fg_dir in /opt/homebrew/bin /usr/local/bin /usr/bin; do
        [ -d "$_fg_dir" ] || continue
        for _fg_cand in "$_fg_dir"/gcc-[0-9]*; do
            [ -x "$_fg_cand" ] || continue
            _fg_base="${_fg_cand##*/}"
            _fg_num="${_fg_base#gcc-}"
            case "$_fg_num" in
                *[!0-9]*) continue ;;
            esac
            if [ "$_fg_num" -gt "$_fg_best_ver" ] && pir_is_real_gcc "$_fg_cand" "$_fg_want"; then
                _fg_best="$_fg_cand"
                _fg_best_ver="$_fg_num"
            fi
        done
    done
    if [ -n "$_fg_best" ]; then
        printf '%s\n' "$_fg_best"
        return 0
    fi
    return 1
}

# pir_gnat_largs: prints Darwin SDK linker args for gnatmake (empty on Linux/BSD).
pir_gnat_largs() {
    if [ "$PIR_HOST_OS" = "Darwin" ]; then
        _sdk="${MACOS_SDK:-$(xcrun --show-sdk-path 2>/dev/null || true)}"
        if [ -n "$_sdk" ]; then
            printf '%s\n' "-largs -B/usr/bin -Wl,-syslibroot,$_sdk"
        fi
    fi
}

# pir_find_ld [repo_root]
# Locates PIR's built-in universal linker (pirld) first, falling back to ld.lld.
pir_find_ld() {
    _fld_root="${1:-.}"
    if [ -n "${PIRLD:-}" ] && [ -x "$PIRLD" ]; then
        printf '%s\n' "$PIRLD"
        return 0
    fi
    for _fld_cand in "$_fld_root/build/pirld" "./build/pirld" "$_fld_root/build/pirld-san" "./build/pirld-san" \
                     pirld /opt/homebrew/opt/llvm/bin/ld.lld /opt/homebrew/opt/lld/bin/ld.lld \
                     /usr/local/opt/llvm/bin/ld.lld /usr/local/opt/llvm@17/bin/ld.lld ld.lld; do
        case "$_fld_cand" in
            /*|./*)
                if [ -x "$_fld_cand" ]; then
                    printf '%s\n' "$_fld_cand"
                    return 0
                fi
                ;;
            *)
                if command -v "$_fld_cand" >/dev/null 2>&1; then
                    command -v "$_fld_cand"
                    return 0
                fi
                ;;
        esac
    done
    return 1
}
