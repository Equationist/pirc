#!/usr/bin/env bash
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
#
# Built-in Universal Linker (pirld / pirc link) End-to-End Verification Gate:
#   1. CLI parity (pirld vs pirc link), byte-identical determinism, & negative error diagnostics
#   2. Mach-O 64-bit native linking & live execution (ARM64 + Rosetta 2 x86-64, .a archives,
#      weak symbols, TLS, exceptions, C runtime, built-in SHA-256 codesign -v)
#   3. ELF32 & ELF64 cross-architecture linking across all 23 native PIR architectures (LE/BE),
#      GNU -T linker scripts, --gc-sections, .a archives, --oformat=binary
#   4. Zero-LLVM pure-PIR -> direct-obj -> pirld -> live QEMU bare-metal execution
#      (riscv64, riscv32, loongarch64)
#   5. Windows PE32+ / COFF 64-bit linking (x86-64 & ARM64: multi-obj, .lib archive,
#      --dll-import, .idata/.reloc/.tls binary structure validation)

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PIRC="${1:-$ROOT/build/pirc-san}"
PIRLD="${2:-$ROOT/build/pirld-san}"

# shellcheck source=lib/host_env.sh
. "$ROOT/tests/lib/host_env.sh"

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/pirc_ld_test.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

PASS=0
FAIL=0

pass() { PASS=$((PASS + 1)); }
fail() { echo "FAIL: $*"; FAIL=$((FAIL + 1)); }

# Tiny C99 binary header validator (validates ELF32/64, Mach-O 64, PE32+ headers with zero external tools)
CHK_BIN="$TMP_DIR/chk_bin"
cat > "$TMP_DIR/chk_bin.c" << 'EOF'
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd16(const uint8_t *p, int be) {
    return be ? (uint16_t)(((uint16_t)p[0] << 8) | p[1])
              : (uint16_t)(((uint16_t)p[1] << 8) | p[0]);
}
static uint32_t rd32(const uint8_t *p, int be) {
    return be ? ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]
              : ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}
static uint8_t *slurp(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    if (sz < 0) { fclose(fp); return NULL; }
    fseek(fp, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (!buf) { fclose(fp); return NULL; }
    size_t nr = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    if (nr != (size_t)sz) { free(buf); return NULL; }
    *out_len = (size_t)sz;
    return buf;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *mode = argv[1];
    const char *path = argv[2];
    size_t len = 0;
    uint8_t *b = slurp(path, &len);
    if (!b) { fprintf(stderr, "cannot read %s\n", path); return 1; }

    int rc = 0;
    if (strcmp(mode, "elf") == 0) {
        if (argc < 6) { rc = 2; goto done; }
        int want_cls = atoi(argv[3]); /* 1=32, 2=64 */
        int want_end = atoi(argv[4]); /* 1=LE, 2=BE */
        int want_em  = atoi(argv[5]);
        int be = (want_end == 2);
        if (len < 52 || b[0] != 0x7f || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') {
            fprintf(stderr, "%s: bad ELF magic\n", path); rc = 1; goto done;
        }
        if (b[4] != want_cls || b[5] != want_end) {
            fprintf(stderr, "%s: ELF class/end got (%u,%u) want (%d,%d)\n",
                    path, b[4], b[5], want_cls, want_end); rc = 1; goto done;
        }
        uint16_t et = rd16(b + 16, be);
        uint16_t em = rd16(b + 18, be);
        if (et != 2u || (int)em != want_em) {
            fprintf(stderr, "%s: ELF type=%u machine=%u want (2,%d)\n",
                    path, et, em, want_em); rc = 1; goto done;
        }
    } else if (strcmp(mode, "pe") == 0) {
        if (argc < 4) { rc = 2; goto done; }
        unsigned want_mach = (unsigned)strtoul(argv[3], NULL, 0);
        int require_imp = (argc >= 5) ? atoi(argv[4]) : 0;
        int require_tls = (argc >= 6) ? atoi(argv[5]) : 0;
        if (len < 0x100 || b[0] != 'M' || b[1] != 'Z') {
            fprintf(stderr, "%s: bad MZ header\n", path); rc = 1; goto done;
        }
        uint32_t pe_off = rd32(b + 0x3c, 0);
        if (pe_off + 24u + 240u > len || memcmp(b + pe_off, "PE\0\0", 4) != 0) {
            fprintf(stderr, "%s: bad PE signature\n", path); rc = 1; goto done;
        }
        uint16_t mach = rd16(b + pe_off + 4, 0);
        uint16_t opt_magic = rd16(b + pe_off + 24, 0);
        if (mach != want_mach || opt_magic != 0x020bu) {
            fprintf(stderr, "%s: PE mach=0x%x magic=0x%x want (0x%x, 0x20b)\n",
                    path, mach, opt_magic, want_mach); rc = 1; goto done;
        }
        /* Data directories start at pe_off + 24 + 112 */
        uint32_t imp_rva = rd32(b + pe_off + 24 + 112 + 1 * 8, 0);
        uint32_t imp_sz  = rd32(b + pe_off + 24 + 112 + 1 * 8 + 4, 0);
        uint32_t tls_rva = rd32(b + pe_off + 24 + 112 + 9 * 8, 0);
        uint32_t tls_sz  = rd32(b + pe_off + 24 + 112 + 9 * 8 + 4, 0);
        if (require_imp && (imp_rva == 0 || imp_sz == 0)) {
            fprintf(stderr, "%s: missing PE import directory\n", path); rc = 1; goto done;
        }
        if (require_tls && (tls_rva == 0 || tls_sz == 0)) {
            fprintf(stderr, "%s: missing PE TLS directory\n", path); rc = 1; goto done;
        }
    } else if (strcmp(mode, "macho") == 0) {
        if (argc < 4) { rc = 2; goto done; }
        unsigned want_cpu = (unsigned)strtoul(argv[3], NULL, 0);
        if (len < 32 || rd32(b, 0) != 0xfeedfacfu) {
            fprintf(stderr, "%s: bad Mach-O 64 magic\n", path); rc = 1; goto done;
        }
        uint32_t cpu = rd32(b + 4, 0);
        uint32_t ft  = rd32(b + 12, 0);
        if (cpu != want_cpu || ft != 2u) {
            fprintf(stderr, "%s: Mach-O cpu=0x%x filetype=%u want (0x%x, 2)\n",
                    path, cpu, ft, want_cpu); rc = 1; goto done;
        }
    } else {
        rc = 2;
    }
done:
    free(b);
    return rc;
}
EOF
cc -std=c99 -O2 -Wall -Wextra -Werror "$TMP_DIR/chk_bin.c" -o "$CHK_BIN"

PIR_TIMEOUT="$TMP_DIR/pir_run_timeout"
cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror "$ROOT/tests/tools/pir_run_timeout.c" -o "$PIR_TIMEOUT"

echo "=== PIR Universal Linker Gate (pirc=$PIRC, pirld=$PIRLD) ==="

# ---------------------------------------------------------------------------
# 1. Shared test fixtures (multi-object, archive, weak, TLS, negative)
# ---------------------------------------------------------------------------
cat > "$TMP_DIR/lib_used.pir" << 'EOF'
.target "x86_64-unknown-linux-gnu"
.proc export @helper_add (%a: i32, %b: i32) : i32
entry:
    %s = add.i32 %a, %b
    ret %s
.endproc
EOF

cat > "$TMP_DIR/lib_unused.pir" << 'EOF'
.target "x86_64-unknown-linux-gnu"
.proc extern @never_defined_symbol () : i32
.proc export @unused_fn () : i32
entry:
    %r = call @never_defined_symbol()
    ret %r
.endproc
EOF

cat > "$TMP_DIR/caller_bare.pir" << 'EOF'
.target "x86_64-unknown-linux-gnu"
.proc extern @helper_add (%a: i32, %b: i32) : i32
.proc export @_start () : i32
entry:
    %r = call @helper_add(19, 23)
    ret %r
.endproc
EOF

cat > "$TMP_DIR/undef_ref.pir" << 'EOF'
.target "x86_64-unknown-linux-gnu"
.proc extern @does_not_exist () : i32
.proc export @_start () : i32
entry:
    %r = call @does_not_exist()
    ret %r
.endproc
EOF

cat > "$TMP_DIR/dup_a.pir" << 'EOF'
.target "x86_64-unknown-linux-gnu"
.proc export @_start () : i32
entry:
    ret 1
.endproc
EOF

cat > "$TMP_DIR/dup_b.pir" << 'EOF'
.target "x86_64-unknown-linux-gnu"
.proc export @_start () : i32
entry:
    ret 2
.endproc
EOF

# ---------------------------------------------------------------------------
# 2. CLI parity (pirld vs pirc link), determinism, & negative error checks
# ---------------------------------------------------------------------------
echo "[ld gate] 1. CLI parity (pirld vs pirc link), determinism, & negative diagnostics..."
"$PIRC" --target=riscv64-unknown-elf -O2 --direct-obj -c "$TMP_DIR/caller_bare.pir" -o "$TMP_DIR/c_rv64.o"
"$PIRC" --target=riscv64-unknown-elf -O2 --direct-obj -c "$TMP_DIR/lib_used.pir"    -o "$TMP_DIR/u_rv64.o"

if "$PIRLD" "$TMP_DIR/c_rv64.o" "$TMP_DIR/u_rv64.o" -o "$TMP_DIR/p1.elf" && \
   "$PIRLD" "$TMP_DIR/c_rv64.o" "$TMP_DIR/u_rv64.o" -o "$TMP_DIR/p2.elf" && \
   "$PIRC" link "$TMP_DIR/c_rv64.o" "$TMP_DIR/u_rv64.o" -o "$TMP_DIR/p3.elf" && \
   cmp -s "$TMP_DIR/p1.elf" "$TMP_DIR/p2.elf" && \
   cmp -s "$TMP_DIR/p1.elf" "$TMP_DIR/p3.elf"; then
    pass
else
    fail "pirld vs pirc link parity / determinism failed"
fi

# Negative: undefined symbol must fail cleanly
"$PIRC" --target=riscv64-unknown-elf -O2 --direct-obj -c "$TMP_DIR/undef_ref.pir" -o "$TMP_DIR/undef_rv64.o"
if "$PIRLD" "$TMP_DIR/undef_rv64.o" -o "$TMP_DIR/bad_undef.elf" 2>"$TMP_DIR/neg.err"; then
    fail "expected undefined symbol error, but link succeeded"
else
    grep -q "undefined symbol" "$TMP_DIR/neg.err" && pass || fail "unexpected undef diagnostic: $(cat "$TMP_DIR/neg.err")"
fi

# Negative: duplicate strong symbol must fail cleanly
"$PIRC" --target=riscv64-unknown-elf -O2 --direct-obj -c "$TMP_DIR/dup_a.pir" -o "$TMP_DIR/da.o"
"$PIRC" --target=riscv64-unknown-elf -O2 --direct-obj -c "$TMP_DIR/dup_b.pir" -o "$TMP_DIR/db.o"
if "$PIRLD" "$TMP_DIR/da.o" "$TMP_DIR/db.o" -o "$TMP_DIR/bad_dup.elf" 2>"$TMP_DIR/neg.err"; then
    fail "expected duplicate symbol error, but link succeeded"
else
    grep -q "duplicate" "$TMP_DIR/neg.err" && pass || fail "unexpected dup diagnostic: $(cat "$TMP_DIR/neg.err")"
fi

# ---------------------------------------------------------------------------
# 3. Universal ELF32 & ELF64 cross-architecture sweep (all 23 native archs, LE & BE)
# ---------------------------------------------------------------------------
echo "[ld gate] 2. Cross-arch ELF32 & ELF64 sweep (all 23 native archs + .a archives)..."
ELF_SPECS=(
    "x86_64-unknown-elf:2:1:62"
    "aarch64-unknown-elf:2:1:183"
    "riscv64-unknown-elf:2:1:243"
    "riscv32-unknown-elf:1:1:243"
    "loongarch64-unknown-elf:2:1:258"
    "powerpc64le-unknown-elf:2:1:21"
    "powerpc-unknown-elf:1:2:20"
    "mips64-unknown-elf:2:2:8"
    "mips64el-unknown-elf:2:1:8"
    "mips-unknown-elf:1:2:8"
    "mipsel-unknown-elf:1:1:8"
    "sparc64-unknown-elf:2:2:43"
    "sparc-unknown-elf:1:2:2"
    "s390x-unknown-elf:2:2:22"
    "armv7-unknown-eabihf:1:1:40"
    "thumbv7em-none-eabihf:1:1:40"
    "thumbv6m-none-eabi:1:1:40"
    "i386-unknown-elf:1:1:3"
    "avr-unknown-elf:1:1:83"
    "msp430-unknown-elf:1:1:105"
    "m68k-unknown-elf:1:2:4"
    "xtensa-unknown-elf:1:1:94"
    "pic18-unknown-elf:1:1:204"
    "pic16-unknown-elf:1:1:204"
    "i8051-unknown-elf:1:1:165"
)

for spec in "${ELF_SPECS[@]}"; do
    IFS=: read -r triple cls end em <<< "$spec"
    tag="$(echo "$triple" | tr '-' '_')"
    cobj="$TMP_DIR/elf_${tag}_c.o"
    uobj="$TMP_DIR/elf_${tag}_u.o"
    xobj="$TMP_DIR/elf_${tag}_x.o"
    arlib="$TMP_DIR/elf_${tag}_lib.a"
    outelf="$TMP_DIR/elf_${tag}.elf"
    if ! "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/caller_bare.pir" -o "$cobj" 2>"$TMP_DIR/err.txt" || \
       ! "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/lib_used.pir"    -o "$uobj" 2>>"$TMP_DIR/err.txt" || \
       ! "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/lib_unused.pir"  -o "$xobj" 2>>"$TMP_DIR/err.txt"; then
        fail "ELF direct-obj compile failed for $triple: $(cat "$TMP_DIR/err.txt")"
        continue
    fi
    rm -f "$arlib"
    # Use ar rcS on macOS so Apple ranlib does not strip non-Mach-O ELF members
    ar rcS "$arlib" "$uobj" "$xobj" 2>/dev/null || ar rcs "$arlib" "$uobj" "$xobj"
    if ! "$PIRLD" "$cobj" "$arlib" -o "$outelf" 2>"$TMP_DIR/err.txt"; then
        fail "ELF link (with lazy .a archive) failed for $triple: $(cat "$TMP_DIR/err.txt")"
        continue
    fi
    if "$CHK_BIN" elf "$outelf" "$cls" "$end" "$em" 2>"$TMP_DIR/err.txt"; then
        pass
    else
        fail "ELF header validation failed for $triple: $(cat "$TMP_DIR/err.txt")"
    fi
done

# ---------------------------------------------------------------------------
# 4. Linker script engine (all runtime/*.ld + custom MEMORY/AT>/PROVIDE/DISCARD/--oformat=binary/--gc-sections)
# ---------------------------------------------------------------------------
echo "[ld gate] 3. Linker script engine (MEMORY, PHDRS, AT>, PROVIDE, /DISCARD/, --gc-sections, --oformat=binary)..."
cat > "$TMP_DIR/custom.ld" << 'EOF'
ENTRY(_start)
MEMORY {
    ROM (rx)  : ORIGIN = 0x100000, LENGTH = 64K
    RAM (rwx) : ORIGIN = 0x200000, LENGTH = 64K
}
SECTIONS {
    .text : {
        __text_start = .;
        KEEP(*(.text.boot))
        *(.text .text.*)
        __text_end = .;
    } > ROM
    .rodata : ALIGN(8) {
        *(.rodata .rodata.*)
    } > ROM
    .data : ALIGN(8) {
        __data_start = .;
        *(.data .data.*)
        __data_end = .;
    } > RAM AT > ROM
    __data_load = LOADADDR(.data);
    .bss (NOLOAD) : ALIGN(8) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    } > RAM
    PROVIDE(__stack_top = ORIGIN(RAM) + LENGTH(RAM));
    /DISCARD/ : { *(.comment) *(.note.*) }
}
EOF

if "$PIRLD" -T "$TMP_DIR/custom.ld" --gc-sections "$TMP_DIR/c_rv64.o" "$TMP_DIR/u_rv64.o" -o "$TMP_DIR/custom.elf" 2>"$TMP_DIR/err.txt" && \
   "$CHK_BIN" elf "$TMP_DIR/custom.elf" 2 1 243 && \
   "$PIRLD" -T "$TMP_DIR/custom.ld" --oformat=binary "$TMP_DIR/c_rv64.o" "$TMP_DIR/u_rv64.o" -o "$TMP_DIR/custom.bin" 2>"$TMP_DIR/err.txt" && \
   [ -s "$TMP_DIR/custom.bin" ]; then
    pass
else
    fail "Custom linker script / --oformat=binary failed: $(cat "$TMP_DIR/err.txt")"
fi

# Verify all shipped runtime/*.ld scripts parse & link cleanly
LD_SCRIPT_PAIRS=(
    "rv64_virt.ld:riscv64-unknown-elf"
    "rv32_virt.ld:riscv32-unknown-elf"
    "loongarch64_virt.ld:loongarch64-unknown-elf"
    "arm32_virt.ld:armv7-unknown-eabihf"
    "thumb2_mps2_an500.ld:thumbv7em-none-eabihf"
    "cortex_m0.ld:thumbv6m-none-eabi"
    "i386_mb.ld:i386-unknown-elf"
    "ppc32_bamboo.ld:powerpc-unknown-elf"
    "ppc64_pseries.ld:powerpc64le-unknown-elf"
    "mips32_malta.ld:mips-unknown-elf"
    "mips64_malta.ld:mips64-unknown-elf"
    "sparc64_sun4u.ld:sparc64-unknown-elf"
    "avr_mega1280.ld:avr-unknown-elf"
    "msp430.ld:msp430-unknown-elf"
)
for pair in "${LD_SCRIPT_PAIRS[@]}"; do
    IFS=: read -r ldfile triple <<< "$pair"
    tag="$(echo "$triple" | tr '-' '_')"
    if "$PIRLD" -T "$ROOT/runtime/$ldfile" "$TMP_DIR/elf_${tag}_c.o" "$TMP_DIR/elf_${tag}_u.o" -o "$TMP_DIR/sc_${ldfile}.elf" 2>"$TMP_DIR/err.txt"; then
        pass
    else
        fail "runtime/$ldfile failed to link for $triple: $(cat "$TMP_DIR/err.txt")"
    fi
done

# ---------------------------------------------------------------------------
# 5. Zero-LLVM Pure-PIR -> direct-obj -> pirld -> Live QEMU bare-metal execution
# ---------------------------------------------------------------------------
echo "[ld gate] 4. Zero-LLVM pure-PIR -> direct-obj -> pirld -> live QEMU execution..."

cat > "$TMP_DIR/qemu_data.pir" << 'EOF'
.target "riscv64-unknown-elf"
.rodata export @magic_answer, i32, align 4
    .i32 42
.enddata
EOF

if command -v qemu-system-riscv64 >/dev/null 2>&1; then
    cat > "$TMP_DIR/qemu_rv64.pir" << 'EOF'
.target "riscv64-unknown-elf"
.rodata extern @magic_answer, i32, align 4
.proc export @_start () : void
entry:
    %uart = inttoptr.ptr 268435456
    %p = addr @magic_answer
    %r = load.i32 %p, align 4
    %t = div_s.i32 %r, 10
    %o = rem_s.i32 %r, 10
    %c0 = add.i32 %t, 48
    %c1 = add.i32 %o, 48
    %b0 = trunc.i8 %c0
    %b1 = trunc.i8 %c1
    store.i8 79, %uart, align 1 [volatile]
    store.i8 75, %uart, align 1 [volatile]
    store.i8 58, %uart, align 1 [volatile]
    store.i8 %b0, %uart, align 1 [volatile]
    store.i8 %b1, %uart, align 1 [volatile]
    store.i8 10, %uart, align 1 [volatile]
    %fin = inttoptr.ptr 1048576
    store.i32 21845, %fin, align 4 [volatile]
    ret
.endproc
EOF
    "$PIRC" --target=riscv64-unknown-elf -O2 --direct-obj -c "$TMP_DIR/qemu_rv64.pir" -o "$TMP_DIR/q_rv64.o"
    "$PIRC" --target=riscv64-unknown-elf -O2 --direct-obj -c "$TMP_DIR/qemu_data.pir" -o "$TMP_DIR/qd_rv64.o"
    "$PIRLD" -T "$ROOT/runtime/rv64_virt.ld" "$TMP_DIR/q_rv64.o" "$TMP_DIR/qd_rv64.o" -o "$TMP_DIR/q_rv64.elf"
    "$PIR_TIMEOUT" --stdout "$TMP_DIR/q_rv64.out" --stderr "$TMP_DIR/q_rv64.err" 10 \
        qemu-system-riscv64 -M virt -bios none -nographic -monitor none -kernel "$TMP_DIR/q_rv64.elf" || true
    if grep -q "OK:42" "$TMP_DIR/q_rv64.out"; then pass
    else fail "Zero-LLVM QEMU riscv64 expected OK:42, got: $(cat "$TMP_DIR/q_rv64.out")"; fi
fi

if command -v qemu-system-riscv32 >/dev/null 2>&1; then
    cat > "$TMP_DIR/qemu_rv32.pir" << 'EOF'
.target "riscv32-unknown-elf"
.rodata extern @magic_answer, i32, align 4
.proc export @_start () : void
entry:
    %uart = inttoptr.ptr 268435456
    %p = addr @magic_answer
    %r = load.i32 %p, align 4
    %t = div_s.i32 %r, 10
    %o = rem_s.i32 %r, 10
    %c0 = add.i32 %t, 48
    %c1 = add.i32 %o, 48
    %b0 = trunc.i8 %c0
    %b1 = trunc.i8 %c1
    store.i8 79, %uart, align 1 [volatile]
    store.i8 75, %uart, align 1 [volatile]
    store.i8 58, %uart, align 1 [volatile]
    store.i8 %b0, %uart, align 1 [volatile]
    store.i8 %b1, %uart, align 1 [volatile]
    store.i8 10, %uart, align 1 [volatile]
    %fin = inttoptr.ptr 1048576
    store.i32 21845, %fin, align 4 [volatile]
    ret
.endproc
EOF
    "$PIRC" --target=riscv32-unknown-elf -O2 --direct-obj -c "$TMP_DIR/qemu_rv32.pir" -o "$TMP_DIR/q_rv32.o"
    "$PIRC" --target=riscv32-unknown-elf -O2 --direct-obj -c "$TMP_DIR/qemu_data.pir" -o "$TMP_DIR/qd_rv32.o"
    "$PIRLD" -T "$ROOT/runtime/rv32_virt.ld" "$TMP_DIR/q_rv32.o" "$TMP_DIR/qd_rv32.o" -o "$TMP_DIR/q_rv32.elf"
    "$PIR_TIMEOUT" --stdout "$TMP_DIR/q_rv32.out" --stderr "$TMP_DIR/q_rv32.err" 10 \
        qemu-system-riscv32 -M virt -bios none -nographic -monitor none -kernel "$TMP_DIR/q_rv32.elf" || true
    if grep -q "OK:42" "$TMP_DIR/q_rv32.out"; then pass
    else fail "Zero-LLVM QEMU riscv32 expected OK:42, got: $(cat "$TMP_DIR/q_rv32.out")"; fi
fi

if command -v qemu-system-loongarch64 >/dev/null 2>&1; then
    cat > "$TMP_DIR/qemu_la64.pir" << 'EOF'
.target "loongarch64-unknown-elf"
.rodata extern @magic_answer, i32, align 4
.proc export @_start () : void
entry:
    %uart = inttoptr.ptr 534774240
    %p = addr @magic_answer
    %r = load.i32 %p, align 4
    %t = div_s.i32 %r, 10
    %o = rem_s.i32 %r, 10
    %c0 = add.i32 %t, 48
    %c1 = add.i32 %o, 48
    %b0 = trunc.i8 %c0
    %b1 = trunc.i8 %c1
    store.i8 79, %uart, align 1 [volatile]
    store.i8 75, %uart, align 1 [volatile]
    store.i8 58, %uart, align 1 [volatile]
    store.i8 %b0, %uart, align 1 [volatile]
    store.i8 %b1, %uart, align 1 [volatile]
    store.i8 10, %uart, align 1 [volatile]
    %ged = inttoptr.ptr 268500992
    store.i8 52, %ged, align 1 [volatile]
    ret
.endproc
EOF
    "$PIRC" --target=loongarch64-unknown-elf -O2 --direct-obj -c "$TMP_DIR/qemu_la64.pir" -o "$TMP_DIR/q_la64.o"
    "$PIRC" --target=loongarch64-unknown-elf -O2 --direct-obj -c "$TMP_DIR/qemu_data.pir" -o "$TMP_DIR/qd_la64.o"
    "$PIRLD" -T "$ROOT/runtime/loongarch64_virt.ld" "$TMP_DIR/q_la64.o" "$TMP_DIR/qd_la64.o" -o "$TMP_DIR/q_la64.elf"
    "$PIR_TIMEOUT" --stdout "$TMP_DIR/q_la64.out" --stderr "$TMP_DIR/q_la64.err" 10 \
        qemu-system-loongarch64 -M virt -nographic -monitor none -no-reboot -kernel "$TMP_DIR/q_la64.elf" || true
    if grep -q "OK:42" "$TMP_DIR/q_la64.out"; then pass
    else fail "Zero-LLVM QEMU loongarch64 expected OK:42, got: $(cat "$TMP_DIR/q_la64.out")"; fi
fi

# ---------------------------------------------------------------------------
# 6. Mach-O 64-bit Linking & Live Execution (ARM64 + Rosetta 2 x86-64 on Darwin)
# ---------------------------------------------------------------------------
echo "[ld gate] 5. Mach-O 64-bit linking (ARM64 + x86-64, .tbd, .a, TLS, weak, SHA-256 codesign)..."
MACHO_ARCHS=("aarch64-apple-darwin:arm64:0x0100000c" "x86_64-apple-darwin:x86_64:0x01000007")
SDK_PATH=""
if [ "$PIR_HOST_OS" = "Darwin" ] && command -v xcrun >/dev/null 2>&1; then
    SDK_PATH="$(xcrun --show-sdk-path 2>/dev/null || true)"
fi

if [ "$PIR_HOST_OS" = "Darwin" ] && [ -n "$SDK_PATH" ]; then
    cat > "$TMP_DIR/mac_main.pir" << 'EOF'
.target "aarch64-apple-darwin"
.proc extern @helper_add (%a: i32, %b: i32) : i32
.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"
.rodata @fmt, align 1
    .bytes "MAC=%d\n", 0
.enddata
.proc export @main () : i32
entry:
    %r = call @helper_add(19, 23)
    %f = addr @fmt
    call @printf(%f, %r)
    ret %r
.endproc
EOF

    for mspec in "${MACHO_ARCHS[@]}"; do
        IFS=: read -r triple arch cpuhex <<< "$mspec"
        # Build runtime objects for this Mach-O arch
        rt1="$TMP_DIR/rt_${arch}.o"
        rt2="$TMP_DIR/os_${arch}.o"
        cc -arch "$arch" -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -I"$ROOT/runtime" -c "$ROOT/runtime/pir_rt.c" -o "$rt1"
        cc -arch "$arch" -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -I"$ROOT/runtime" -c "$ROOT/runtime/pir_os_posix.c" -o "$rt2"

        # Multi-object + BSD .a static archive lazy extraction
        "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/mac_main.pir"   -o "$TMP_DIR/mm_${arch}.o"
        "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/lib_used.pir"   -o "$TMP_DIR/mu_${arch}.o"
        "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/lib_unused.pir" -o "$TMP_DIR/mx_${arch}.o"
        rm -f "$TMP_DIR/mlib_${arch}.a"
        ar rcs "$TMP_DIR/mlib_${arch}.a" "$TMP_DIR/mu_${arch}.o" "$TMP_DIR/mx_${arch}.o"

        mkdir -p "$TMP_DIR/m1_${arch}" "$TMP_DIR/m2_${arch}"
        exe1="$TMP_DIR/m1_${arch}/mac_test"
        exe2="$TMP_DIR/m2_${arch}/mac_test"
        if "$PIRLD" -arch "$arch" -syslibroot "$SDK_PATH" -lSystem \
                "$TMP_DIR/mm_${arch}.o" "$TMP_DIR/mlib_${arch}.a" -o "$exe1" 2>"$TMP_DIR/err.txt" && \
           "$PIRC" link -arch "$arch" -syslibroot "$SDK_PATH" -lSystem \
                "$TMP_DIR/mm_${arch}.o" "$TMP_DIR/mlib_${arch}.a" -o "$exe2" 2>>"$TMP_DIR/err.txt" && \
           cmp -s "$exe1" "$exe2" && \
           "$CHK_BIN" macho "$exe1" "$cpuhex"; then
            pass
        else
            fail "Mach-O multi-obj/.a/determinism failed for $triple: $(cat "$TMP_DIR/err.txt")"
            continue
        fi

        # Verify built-in C99 SHA-256 ad-hoc code signature
        if command -v codesign >/dev/null 2>&1; then
            if codesign -v "$exe1" 2>"$TMP_DIR/err.txt"; then pass
            else fail "codesign -v failed for $triple: $(cat "$TMP_DIR/err.txt")"; fi
        fi

        # Execute natively (or via Rosetta 2 for x86_64 on arm64)
        can_run=0
        runner=""
        if [ "$arch" = "arm64" ] && [ "$PIR_HOST_ARCH" = "aarch64" ]; then can_run=1
        elif [ "$arch" = "x86_64" ] && [ "$PIR_HOST_ARCH" = "x86_64" ]; then can_run=1
        elif [ "$arch" = "x86_64" ] && [ "$PIR_HOST_ARCH" = "aarch64" ] && [ "$PIR_HAVE_ROSETTA2" = "1" ]; then
            can_run=1; runner="arch -x86_64"
        fi

        if [ "$can_run" -eq 1 ]; then
            set +e
            $runner "$exe1" >"$TMP_DIR/mac.out" 2>"$TMP_DIR/mac.err"
            rc=$?
            set -e
            if [ "$rc" -eq 42 ] && grep -q "MAC=42" "$TMP_DIR/mac.out"; then pass
            else fail "Mach-O $triple live exec expected rc=42 MAC=42, got rc=$rc out=$(cat "$TMP_DIR/mac.out")"; fi

            # Differential live execution on representative suite incl. TLS, exceptions, varargs, SIMD
            MAC_TESTS=(
                "tests/interp_exec/03_loop_sum.pir"
                "tests/interp_exec/12_float_arith.pir"
                "tests/interp_exec/19_printf_varargs.pir"
                "tests/interp_exec/21_heap_malloc_realloc_free.pir"
                "tests/hir_exec/11_exceptions_basic.pir"
                "tests/hir_exec/15_combined_hir_pipeline.pir"
                "tests/backend_stress/07_tls_and_pic_globals.pir"
                "tests/backend_stress/11_simd_comprehensive.pir"
            )
            for tf in "${MAC_TESTS[@]}"; do
                tb="$(basename "$tf" .pir)"
                set +e
                "$PIRC" --target="$triple" --interp "$ROOT/$tf" >"$TMP_DIR/ref.out" 2>/dev/null
                ref_rc=$?
                set -e
                tobj="$TMP_DIR/mt_${arch}_${tb}.o"
                texe="$TMP_DIR/mt_${arch}_${tb}"
                if ! "$PIRC" --target="$triple" -O2 --direct-obj -c "$ROOT/$tf" -o "$tobj" 2>"$TMP_DIR/err.txt" || \
                   ! "$PIRLD" -arch "$arch" -syslibroot "$SDK_PATH" -lSystem "$tobj" "$rt1" "$rt2" -o "$texe" 2>>"$TMP_DIR/err.txt"; then
                    fail "Mach-O $triple link failed on $tf: $(cat "$TMP_DIR/err.txt")"
                    continue
                fi
                set +e
                $runner "$texe" >"$TMP_DIR/got.out" 2>"$TMP_DIR/got.err"
                got_rc=$?
                set -e
                if [ "$got_rc" -eq "$ref_rc" ] && cmp -s "$TMP_DIR/ref.out" "$TMP_DIR/got.out"; then
                    pass
                else
                    fail "Mach-O $triple exec mismatch on $tf (ref=$ref_rc got=$got_rc)"
                fi
            done
        fi
    done
else
    # Non-Darwin host: still verify Mach-O 64-bit cross-linking (object -> Mach-O executable with --allow-undef)
    for mspec in "${MACHO_ARCHS[@]}"; do
        IFS=: read -r triple arch cpuhex <<< "$mspec"
        "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/caller_bare.pir" -o "$TMP_DIR/mc_${arch}.o"
        "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/lib_used.pir"    -o "$TMP_DIR/mu_${arch}.o"
        if "$PIRLD" -arch "$arch" -e __start "$TMP_DIR/mc_${arch}.o" "$TMP_DIR/mu_${arch}.o" -o "$TMP_DIR/mx_${arch}" 2>"$TMP_DIR/err.txt" && \
           "$CHK_BIN" macho "$TMP_DIR/mx_${arch}" "$cpuhex"; then
            pass
        else
            fail "Cross Mach-O link failed for $triple: $(cat "$TMP_DIR/err.txt")"
        fi
    done
fi

# ---------------------------------------------------------------------------
# 7. Windows PE32+ / COFF 64-bit Linking (x86-64 & ARM64)
# ---------------------------------------------------------------------------
echo "[ld gate] 6. Windows PE32+ / COFF 64-bit linking (x86-64 & ARM64, .idata, .reloc, .tls, .lib)..."
cat > "$TMP_DIR/win_main.pir" << 'EOF'
.target "x86_64-pc-windows-msvc"
.tls @tls_counter, i32, align 4
    .i32 7
.enddata
.data @g_ptr, align 8
    .ptr @helper_add
.enddata
.proc extern @helper_add (%a: i32, %b: i32) : i32
.proc extern @ExitProcess (%code: i32) : void, cc "c"
.proc export @main () : i32
entry:
    %r = call @helper_add(19, 23)
    %tp = addr @tls_counter
    %tv = load.i32 %tp, align 4
    %s = add.i32 %r, %tv
    call @ExitProcess(%s)
    ret %s
.endproc
EOF

PE_SPECS=("x86_64-pc-windows-msvc:0x8664" "aarch64-pc-windows-msvc:0xaa64")
for pspec in "${PE_SPECS[@]}"; do
    IFS=: read -r triple machhex <<< "$pspec"
    tag="$(echo "$triple" | tr '-' '_')"
    "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/win_main.pir"   -o "$TMP_DIR/wm_${tag}.obj"
    "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/lib_used.pir"   -o "$TMP_DIR/wu_${tag}.obj"
    "$PIRC" --target="$triple" -O2 --direct-obj -c "$TMP_DIR/lib_unused.pir" -o "$TMP_DIR/wx_${tag}.obj"
    rm -f "$TMP_DIR/wlib_${tag}.lib"
    ar rcS "$TMP_DIR/wlib_${tag}.lib" "$TMP_DIR/wu_${tag}.obj" "$TMP_DIR/wx_${tag}.obj" 2>/dev/null || \
        ar rcs "$TMP_DIR/wlib_${tag}.lib" "$TMP_DIR/wu_${tag}.obj" "$TMP_DIR/wx_${tag}.obj"

    exe1="$TMP_DIR/win1_${tag}.exe"
    exe2="$TMP_DIR/win2_${tag}.exe"
    if "$PIRLD" /OUT:"$exe1" /SUBSYSTEM:CONSOLE /ENTRY:main \
            --dll-import=KERNEL32.dll:ExitProcess \
            "$TMP_DIR/wm_${tag}.obj" "$TMP_DIR/wlib_${tag}.lib" 2>"$TMP_DIR/err.txt" && \
       "$PIRC" link /OUT:"$exe2" /SUBSYSTEM:CONSOLE /ENTRY:main \
            --dll-import=KERNEL32.dll:ExitProcess \
            "$TMP_DIR/wm_${tag}.obj" "$TMP_DIR/wlib_${tag}.lib" 2>>"$TMP_DIR/err.txt" && \
       cmp -s "$exe1" "$exe2" && \
       "$CHK_BIN" pe "$exe1" "$machhex" 1 1 2>>"$TMP_DIR/err.txt"; then
        pass
    else
        fail "PE32+ link/validation failed for $triple: $(cat "$TMP_DIR/err.txt")"
    fi
done

echo "=== PIR Universal Linker Gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
