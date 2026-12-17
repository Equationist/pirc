#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# UEFI Target Test Gate (x86_64-unknown-uefi & aarch64-unknown-uefi):
#   1. Target triple parsing, --print-target-info, --list-targets, invalid arch+uefi rejection
#   2. Direct COFF object emission (-O0 & -O2) + external-assembler fallback check
#   3. Assembly hygiene: zero __chkstk / ___chkstk_ms / _tls_index / TEB TLS references
#   4. PE32+ EFI linking with pirld (-subsystem efi_application, efi_boot_service_driver,
#      efi_runtime_driver, efi_rom, efi-app, /SUBSYSTEM:EFI_APPLICATION), --gc-sections,
#      EfiMain default entry discovery, PE32+ header & .reloc verification, byte determinism
#   5. Live QEMU OVMF boot verification for BOTH x86_64 and aarch64 (-O0 & -O2)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PIRC="${1:-./build/pirc-san}"
PIRLD="${2:-./build/pirld-san}"

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_uefi.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

pass() {
    echo "  PASS: $1"
    PASS=$((PASS + 1))
}

fail() {
    echo "  FAIL: $1"
    FAIL=$((FAIL + 1))
}

# Build timeout helper & strict C99 PE32+ header verifier
PIR_TIMEOUT="$TMP_DIR/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/tools/pir_run_timeout.c" -o "$PIR_TIMEOUT"

PE_CHECK="$TMP_DIR/pe_check"
cat > "$TMP_DIR/pe_check.c" << 'EOF'
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: pe_check <file.efi> <machine_hex> <subsystem_dec> <expect_reloc:0|1>\n");
        return 2;
    }
    const char *path = argv[1];
    uint16_t exp_mach = (uint16_t)strtoul(argv[2], NULL, 16);
    uint16_t exp_sub  = (uint16_t)strtoul(argv[3], NULL, 10);
    int exp_reloc     = atoi(argv[4]);

    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 0x180) { fprintf(stderr, "%s: too small (%ld)\n", path, fsz); fclose(f); return 1; }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf || fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) {
        fprintf(stderr, "%s: read error\n", path);
        free(buf); fclose(f); return 1;
    }
    fclose(f);

    if (buf[0] != 'M' || buf[1] != 'Z') { fprintf(stderr, "%s: bad MZ\n", path); free(buf); return 1; }
    uint32_t lfanew = rd32(buf + 0x3C);
    if (lfanew + 4u + 20u + 240u > (uint32_t)fsz) {
        fprintf(stderr, "%s: bad e_lfanew 0x%x\n", path, lfanew);
        free(buf); return 1;
    }
    if (memcmp(buf + lfanew, "PE\0\0", 4) != 0) {
        fprintf(stderr, "%s: bad PE signature\n", path);
        free(buf); return 1;
    }
    const uint8_t *coff = buf + lfanew + 4u;
    uint16_t mach = rd16(coff + 0u);
    uint16_t nsec = rd16(coff + 2u);
    uint16_t optsz = rd16(coff + 16u);
    uint16_t chars = rd16(coff + 18u);
    if (mach != exp_mach) {
        fprintf(stderr, "%s: machine 0x%04x != 0x%04x\n", path, mach, exp_mach);
        free(buf); return 1;
    }
    if ((chars & 0x0001u) != 0u) {
        fprintf(stderr, "%s: IMAGE_FILE_RELOCS_STRIPPED must not be set\n", path);
        free(buf); return 1;
    }
    if (optsz < 240u) {
        fprintf(stderr, "%s: SizeOfOptionalHeader %u < 240\n", path, optsz);
        free(buf); return 1;
    }
    const uint8_t *opt = coff + 20u;
    uint16_t magic = rd16(opt + 0u);
    if (magic != 0x020Bu) {
        fprintf(stderr, "%s: optional magic 0x%04x != 0x020B (PE32+)\n", path, magic);
        free(buf); return 1;
    }
    uint32_t entry_rva = rd32(opt + 16u);
    if (entry_rva == 0u) {
        fprintf(stderr, "%s: AddressOfEntryPoint is 0\n", path);
        free(buf); return 1;
    }
    uint16_t subsys = rd16(opt + 68u);
    if (subsys != exp_sub) {
        fprintf(stderr, "%s: Subsystem %u != %u\n", path, subsys, exp_sub);
        free(buf); return 1;
    }
    uint16_t dllc = rd16(opt + 70u);
    if ((dllc & 0x8000u) != 0u) {
        fprintf(stderr, "%s: TERMINAL_SERVER_AWARE (0x8000) must be omitted for EFI (got 0x%04x)\n", path, dllc);
        free(buf); return 1;
    }
    if ((dllc & 0x0140u) != 0x0140u) {
        fprintf(stderr, "%s: expected NX_COMPAT|DYNAMIC_BASE (0x0140), got 0x%04x\n", path, dllc);
        free(buf); return 1;
    }
    uint32_t imp_rva   = rd32(opt + 112u + 1u * 8u);
    uint32_t imp_sz    = rd32(opt + 112u + 1u * 8u + 4u);
    uint32_t reloc_rva = rd32(opt + 112u + 5u * 8u);
    uint32_t reloc_sz  = rd32(opt + 112u + 5u * 8u + 4u);
    uint32_t tls_rva   = rd32(opt + 112u + 9u * 8u);
    uint32_t tls_sz    = rd32(opt + 112u + 9u * 8u + 4u);
    if (imp_rva != 0u || imp_sz != 0u) {
        fprintf(stderr, "%s: unexpected DLL imports in standalone EFI image\n", path);
        free(buf); return 1;
    }
    if (tls_rva != 0u || tls_sz != 0u) {
        fprintf(stderr, "%s: unexpected native TLS directory in EFI image\n", path);
        free(buf); return 1;
    }
    if (exp_reloc) {
        if (reloc_rva == 0u || reloc_sz == 0u) {
            fprintf(stderr, "%s: expected non-empty BaseReloc directory\n", path);
            free(buf); return 1;
        }
        if ((dllc & 0x0020u) == 0u) {
            fprintf(stderr, "%s: expected HIGH_ENTROPY_VA (0x0020) when .reloc present\n", path);
            free(buf); return 1;
        }
    }

    int found_reloc_sec = 0;
    const uint8_t *sh = opt + optsz;
    if ((size_t)(sh - buf) + (size_t)nsec * 40u > (size_t)fsz) {
        fprintf(stderr, "%s: section headers exceed file\n", path);
        free(buf); return 1;
    }
    for (uint16_t i = 0; i < nsec; ++i) {
        const uint8_t *s = sh + i * 40u;
        if (memcmp(s, ".reloc\0\0", 8) == 0) found_reloc_sec = 1;
    }
    if (exp_reloc && !found_reloc_sec) {
        fprintf(stderr, "%s: missing .reloc section\n", path);
        free(buf); return 1;
    }
    free(buf);
    return 0;
}
EOF
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror "$TMP_DIR/pe_check.c" -o "$PE_CHECK"

echo "=== UEFI Target Test Suite (pirc: $PIRC, pirld: $PIRLD) ==="

# ---------------------------------------------------------------------------
# 1. Target triple & --print-target-info & --list-targets checks
# ---------------------------------------------------------------------------
echo "[1/5] Target triple parsing & metadata..."

check_target_info() {
    local triple="$1"
    shift
    local out
    if ! out="$("$PIRC" --target="$triple" --print-target-info 2>&1)"; then
        fail "--print-target-info failed for $triple: $out"
        return
    fi
    local kv
    for kv in "$@"; do
        if ! printf '%s\n' "$out" | grep -qxF "$kv"; then
            fail "$triple missing '$kv'"
            return
        fi
    done
    pass "target-info $triple"
}

check_target_info "x86_64-unknown-uefi" \
    "triple=x86_64-unknown-uefi" "arch=x86_64" "os=uefi" "abi=uefi" \
    "obj_format=coff" "pal=uefi" "c_long_bytes=4" "va_list_size=8" \
    "rt_pal=runtime/pir_os_bare.c"
check_target_info "aarch64-unknown-uefi" \
    "triple=aarch64-unknown-uefi" "arch=aarch64" "os=uefi" "abi=uefi" \
    "obj_format=coff" "pal=uefi" "c_long_bytes=4" "va_list_size=8" \
    "rt_pal=runtime/pir_os_bare.c"
check_target_info "x86_64-uefi"  "triple=x86_64-unknown-uefi" "os=uefi" "obj_format=coff"
check_target_info "aarch64-uefi" "triple=aarch64-unknown-uefi" "os=uefi" "obj_format=coff"

for bad in riscv64-unknown-uefi rv64-unknown-uefi i386-unknown-uefi avr-unknown-uefi; do
    if "$PIRC" --target="$bad" --print-target-info >/dev/null 2>&1; then
        fail "invalid UEFI triple '$bad' unexpectedly accepted"
    else
        pass "rejected invalid triple $bad"
    fi
done

LIST_OUT="$("$PIRC" --list-targets)"
if printf '%s\n' "$LIST_OUT" | grep -qxF "x86_64-unknown-uefi" && \
   printf '%s\n' "$LIST_OUT" | grep -qxF "aarch64-unknown-uefi"; then
    pass "--list-targets contains x86_64-unknown-uefi & aarch64-unknown-uefi"
else
    fail "--list-targets missing UEFI targets"
fi

# ---------------------------------------------------------------------------
# 2. Assembly hygiene & external-assembler fallback check
# ---------------------------------------------------------------------------
echo "[2/5] Assembly hygiene (no __chkstk, no TEB TLS, no .tls$)..."

for triple in x86_64-unknown-uefi aarch64-unknown-uefi; do
    for opt in -O0 -O2; do
        asm_f="$TMP_DIR/${triple}_${opt#-}.s"
        if ! "$PIRC" --target="$triple" "$opt" -S \
            "$ROOT/tests/uefi_exec/01_uefi_comprehensive.pir" -o "$asm_f" 2>"$TMP_DIR/err.txt"; then
            fail "$triple $opt -S failed: $(cat "$TMP_DIR/err.txt")"
            continue
        fi
        if grep -Eq '__chkstk|___chkstk_ms|_tls_index|gs:\[88\]|x18, #88|\.tls\$' "$asm_f"; then
            fail "$triple $opt assembly contains forbidden Windows __chkstk or TEB TLS reference"
        else
            pass "$triple $opt asm clean (inline stack probe + non-TEB .tls fallback)"
        fi
    done
    # External-assembler fallback test (--use-external-as -c)
    if command -v clang >/dev/null 2>&1; then
        ext_obj="$TMP_DIR/${triple}_ext.obj"
        if "$PIRC" --target="$triple" -O2 --use-external-as -c \
            "$ROOT/tests/uefi_exec/01_uefi_comprehensive.pir" -o "$ext_obj" 2>"$TMP_DIR/err.txt"; then
            pass "$triple --use-external-as external clang assembly fallback"
        else
            fail "$triple --use-external-as failed: $(cat "$TMP_DIR/err.txt")"
        fi
    fi
done

# ---------------------------------------------------------------------------
# 3. Direct COFF compile + PE32+ EFI linking + header & determinism checks
# ---------------------------------------------------------------------------
echo "[3/5] Direct COFF compile, PE32+ EFI linking, headers & determinism..."

for pair in "x86_64-unknown-uefi:8664:BOOTX64.EFI" "aarch64-unknown-uefi:AA64:BOOTAA64.EFI"; do
    triple="${pair%%:*}"
    rest="${pair#*:}"
    mach="${rest%%:*}"
    bootname="${rest#*:}"

    for opt in -O0 -O2; do
        tag="${triple}_${opt#-}"
        obj="$TMP_DIR/${tag}.obj"
        efi1="$TMP_DIR/${tag}_1.efi"
        efi2="$TMP_DIR/${tag}_2.efi"

        if ! "$PIRC" --target="$triple" "$opt" -c \
            "$ROOT/tests/uefi_exec/01_uefi_comprehensive.pir" -o "$obj" 2>"$TMP_DIR/err.txt"; then
            fail "$triple $opt -c failed: $(cat "$TMP_DIR/err.txt")"
            continue
        fi
        if ! "$PIRLD" -subsystem efi_application "$obj" -o "$efi1" 2>"$TMP_DIR/err.txt"; then
            fail "$triple $opt pirld failed: $(cat "$TMP_DIR/err.txt")"
            continue
        fi
        if ! "$PIRLD" -subsystem efi_application "$obj" -o "$efi2" 2>"$TMP_DIR/err.txt"; then
            fail "$triple $opt pirld (2nd run) failed: $(cat "$TMP_DIR/err.txt")"
            continue
        fi
        if ! cmp -s "$efi1" "$efi2"; then
            fail "$triple $opt non-deterministic PE32+ output"
        else
            pass "$triple $opt deterministic link"
        fi
        if "$PE_CHECK" "$efi1" "$mach" 10 1 2>"$TMP_DIR/err.txt"; then
            pass "$triple $opt PE32+ header & .reloc valid (subsys=10, mach=0x$mach)"
        else
            fail "$triple $opt PE32+ check failed: $(cat "$TMP_DIR/err.txt")"
        fi

        # Stage into ESP directory for live QEMU boot
        esp="$TMP_DIR/esp_${tag}"
        mkdir -p "$esp/EFI/BOOT"
        cp "$efi1" "$esp/EFI/BOOT/$bootname"
    done

    # Check subsystem variants (10, 11, 12, 13) + case-insensitive /SUBSYSTEM:
    obj_o2="$TMP_DIR/${triple}_O2.obj"
    for sub_case in \
        "-subsystem efi-app:10" \
        "-subsystem EFI_BOOT_SERVICE_DRIVER:11" \
        "-subsystem efi_runtime_driver:12" \
        "-subsystem efi_rom:13" \
        "/SUBSYSTEM:EFI_APPLICATION:10"; do
        flags="${sub_case%:*}"
        exp_id="${sub_case##*:}"
        sub_efi="$TMP_DIR/${triple}_sub_${exp_id}.efi"
        # shellcheck disable=SC2086
        if "$PIRLD" $flags "$obj_o2" -o "$sub_efi" 2>"$TMP_DIR/err.txt" && \
           "$PE_CHECK" "$sub_efi" "$mach" "$exp_id" 1 2>"$TMP_DIR/err.txt"; then
            pass "$triple pirld $flags -> subsys=$exp_id"
        else
            fail "$triple pirld $flags failed: $(cat "$TMP_DIR/err.txt")"
        fi
    done

    # Secondary test: EfiMain default entry discovery + --gc-sections
    gc_obj="$TMP_DIR/${triple}_gc.obj"
    gc_efi="$TMP_DIR/${triple}_gc.efi"
    if "$PIRC" --target="$triple" -O2 -c "$ROOT/tests/uefi_exec/02_uefi_gc_efimain.pir" -o "$gc_obj" 2>"$TMP_DIR/err.txt" && \
       "$PIRLD" -subsystem efi_application --gc-sections "$gc_obj" -o "$gc_efi" 2>"$TMP_DIR/err.txt" && \
       "$PE_CHECK" "$gc_efi" "$mach" 10 0 2>"$TMP_DIR/err.txt"; then
        pass "$triple EfiMain + --gc-sections PE32+ valid"
        esp_gc="$TMP_DIR/esp_gc_${triple}"
        mkdir -p "$esp_gc/EFI/BOOT"
        cp "$gc_efi" "$esp_gc/EFI/BOOT/$bootname"
    else
        fail "$triple EfiMain + --gc-sections failed: $(cat "$TMP_DIR/err.txt")"
    fi
done

# ---------------------------------------------------------------------------
# 4. Locate EDK2 OVMF/AAVMF firmware files
# ---------------------------------------------------------------------------
find_first() {
    local p
    for p in "$@"; do
        if [ -r "$p" ]; then
            printf '%s\n' "$p"
            return 0
        fi
    done
    return 1
}

OVMF_X64="$(find_first \
    /opt/homebrew/share/qemu/edk2-x86_64-code.fd \
    /usr/local/share/qemu/edk2-x86_64-code.fd \
    /usr/share/OVMF/OVMF_CODE.fd \
    /usr/share/OVMF/OVMF_CODE_4M.fd \
    /usr/share/qemu/edk2-x86_64-code.fd \
    /usr/share/edk2/ovmf/OVMF_CODE.fd || true)"

OVMF_A64="$(find_first \
    /opt/homebrew/share/qemu/edk2-aarch64-code.fd \
    /usr/local/share/qemu/edk2-aarch64-code.fd \
    /usr/share/AAVMF/AAVMF_CODE.fd \
    /usr/share/qemu-efi-aarch64/QEMU_EFI.fd \
    /usr/share/qemu/edk2-aarch64-code.fd \
    /usr/share/edk2/aarch64/QEMU_EFI.fd || true)"

# ---------------------------------------------------------------------------
# 5. Live QEMU OVMF boot verification (x86_64 & aarch64)
# ---------------------------------------------------------------------------
echo "[4/5] Live QEMU OVMF boot verification (x86_64)..."

run_qemu_x64() {
    local label="$1"
    local esp="$2"
    shift 2
    local log="$TMP_DIR/qemu_${label}.log"
    if ! "$PIR_TIMEOUT" 30 qemu-system-x86_64 \
        -machine q35 -cpu qemu64 -m 256M -nographic -no-reboot -net none \
        -drive "if=pflash,format=raw,readonly=on,file=$OVMF_X64" \
        -drive "format=raw,file=fat:rw:$esp" >"$log" 2>&1; then
        fail "QEMU x86_64 [$label] exited non-zero (see log)"
        tail -n 30 "$log"
        return
    fi
    if grep -q "UEFI_TEST_FAIL" "$log"; then
        fail "QEMU x86_64 [$label] reported UEFI_TEST_FAIL"
        tail -n 30 "$log"
        return
    fi
    local needle
    for needle in "$@"; do
        if ! grep -qF "$needle" "$log"; then
            fail "QEMU x86_64 [$label] missing expected output '$needle'"
            tail -n 30 "$log"
            return
        fi
    done
    pass "QEMU x86_64 [$label] live UEFI boot + clean ResetSystem shutdown"
}

if command -v qemu-system-x86_64 >/dev/null 2>&1 && [ -n "$OVMF_X64" ]; then
    for opt in O0 O2; do
        run_qemu_x64 "comprehensive_${opt}" "$TMP_DIR/esp_x86_64-unknown-uefi_${opt}" \
            "PIRC UEFI SMOKE TEST START" \
            "CHK1_ARITH_CTRL=OK" \
            "CHK2_FLOAT=OK" \
            "CHK3_STRUCT_ABI=OK" \
            "CHK4_VARARGS=OK" \
            "CHK5_RELOC_INDIR=OK" \
            "CHK6_BIG_STACK=OK" \
            "CHK7_TLS_FALLBACK=OK" \
            "UEFI_TEST_PASS"
    done
    run_qemu_x64 "gc_efimain" "$TMP_DIR/esp_gc_x86_64-unknown-uefi" "EFI_MAIN_OK"
else
    echo "  SKIP: qemu-system-x86_64 or edk2-x86_64-code.fd not installed"
fi

echo "[5/5] Live QEMU OVMF boot verification (aarch64)..."

run_qemu_a64() {
    local label="$1"
    local esp="$2"
    shift 2
    local log="$TMP_DIR/qemu_a64_${label}.log"
    if ! "$PIR_TIMEOUT" 30 qemu-system-aarch64 \
        -machine virt -cpu cortex-a57 -m 256M -nographic -no-reboot -net none \
        -drive "if=pflash,format=raw,readonly=on,file=$OVMF_A64" \
        -drive "format=raw,file=fat:rw:$esp" >"$log" 2>&1; then
        fail "QEMU aarch64 [$label] exited non-zero (see log)"
        tail -n 30 "$log"
        return
    fi
    if grep -q "UEFI_TEST_FAIL" "$log"; then
        fail "QEMU aarch64 [$label] reported UEFI_TEST_FAIL"
        tail -n 30 "$log"
        return
    fi
    local needle
    for needle in "$@"; do
        if ! grep -qF "$needle" "$log"; then
            fail "QEMU aarch64 [$label] missing expected output '$needle'"
            tail -n 30 "$log"
            return
        fi
    done
    pass "QEMU aarch64 [$label] live UEFI boot + clean ResetSystem shutdown"
}

if command -v qemu-system-aarch64 >/dev/null 2>&1 && [ -n "$OVMF_A64" ]; then
    for opt in O0 O2; do
        run_qemu_a64 "comprehensive_${opt}" "$TMP_DIR/esp_aarch64-unknown-uefi_${opt}" \
            "PIRC UEFI SMOKE TEST START" \
            "CHK1_ARITH_CTRL=OK" \
            "CHK2_FLOAT=OK" \
            "CHK3_STRUCT_ABI=OK" \
            "CHK4_VARARGS=OK" \
            "CHK5_RELOC_INDIR=OK" \
            "CHK6_BIG_STACK=OK" \
            "CHK7_TLS_FALLBACK=OK" \
            "UEFI_TEST_PASS"
    done
    run_qemu_a64 "gc_efimain" "$TMP_DIR/esp_gc_aarch64-unknown-uefi" "EFI_MAIN_OK"
else
    echo "  SKIP: qemu-system-aarch64 or edk2-aarch64-code.fd not installed"
fi

echo "=== UEFI Test Summary: PASS=$PASS FAIL=$FAIL ==="
[ "$FAIL" -eq 0 ]
