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
    "z80-unknown-elf:1:1:220"
    "stm8-unknown-elf:1:2:186"
    "i8086-unknown-elf:1:1:3"
    "pic24-unknown-elf:1:1:118"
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
    "i8086.ld:i8086-unknown-elf"
    "pic24.ld:pic24-unknown-elf"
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

# ---------------------------------------------------------------------------
# 8. Targeted Regression Suite (ELF GOT/BSS/PHDRS/TLS/SPARC/LA, Scripts, Mach-O, PE, Fuzz/Bounds)
# ---------------------------------------------------------------------------
echo "[ld gate] 7. Targeted regression tests (layout, scripts, arch relocs, Mach-O, PE, malformed inputs)..."

REG_TOOL="$TMP_DIR/ld_reg_tool"
cat > "$TMP_DIR/ld_reg_tool.c" << 'EOF'
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint8_t *d; size_t len, cap; } Buf;
static void b_res(Buf *b, size_t n) {
    if (b->len + n <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 512;
    while (nc < b->len + n) nc *= 2;
    b->d = (uint8_t *)realloc(b->d, nc);
    if (!b->d) abort();
    b->cap = nc;
}
static void b_app(Buf *b, const void *p, size_t n) {
    b_res(b, n);
    if (n) memcpy(b->d + b->len, p, n);
    b->len += n;
}
static void b_z(Buf *b, size_t n) {
    b_res(b, n);
    if (n) memset(b->d + b->len, 0, n);
    b->len += n;
}
static void b_u8(Buf *b, uint8_t v) { b_app(b, &v, 1); }
static void b_u16(Buf *b, uint16_t v, int be) {
    uint8_t p[2];
    if (be) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
    else    { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
    b_app(b, p, 2);
}
static void b_u32(Buf *b, uint32_t v, int be) {
    uint8_t p[4];
    if (be) { p[0]=(uint8_t)(v>>24); p[1]=(uint8_t)(v>>16); p[2]=(uint8_t)(v>>8); p[3]=(uint8_t)v; }
    else    { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
    b_app(b, p, 4);
}
static void b_u64(Buf *b, uint64_t v, int be) {
    if (be) { b_u32(b, (uint32_t)(v >> 32), 1); b_u32(b, (uint32_t)v, 1); }
    else    { b_u32(b, (uint32_t)v, 0); b_u32(b, (uint32_t)(v >> 32), 0); }
}
static void b_fix(Buf *b, const char *s, size_t n) {
    uint8_t tmp[32];
    memset(tmp, 0, sizeof(tmp));
    size_t l = strlen(s);
    if (l > n) l = n;
    memcpy(tmp, s, l);
    b_app(b, tmp, n);
}
static uint32_t b_str(Buf *st, const char *s) {
    if (st->len == 0) b_u8(st, 0);
    uint32_t off = (uint32_t)st->len;
    b_app(st, s, strlen(s) + 1);
    return off;
}
static void write_file(const char *path, const uint8_t *d, size_t n) {
    FILE *fp = fopen(path, "wb");
    if (!fp || (n && fwrite(d, 1, n, fp) != n) || fclose(fp) != 0) abort();
}
static uint8_t *read_file(const char *path, size_t *out_n) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    if (sz < 0) { fclose(fp); return NULL; }
    fseek(fp, 0, SEEK_SET);
    uint8_t *p = (uint8_t *)malloc((size_t)sz + 1);
    if (!p) abort();
    size_t nr = fread(p, 1, (size_t)sz, fp);
    fclose(fp);
    if (nr != (size_t)sz) { free(p); return NULL; }
    *out_n = (size_t)sz;
    return p;
}
static uint16_t rd16(const uint8_t *p, int be) {
    return be ? (uint16_t)(((uint16_t)p[0]<<8)|p[1]) : (uint16_t)(((uint16_t)p[1]<<8)|p[0]);
}
static uint32_t rd32(const uint8_t *p, int be) {
    return be ? ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]
              : ((uint32_t)p[3]<<24)|((uint32_t)p[2]<<16)|((uint32_t)p[1]<<8)|p[0];
}
static uint64_t rd64(const uint8_t *p, int be) {
    return be ? ((uint64_t)rd32(p,1)<<32)|rd32(p+4,1) : ((uint64_t)rd32(p+4,0)<<32)|rd32(p,0);
}

/* Emit a minimal ELF64 object with custom sections, symbols, and relocations */
typedef struct {
    const char *name; uint32_t type; uint64_t flags, align, size;
    const uint8_t *data; uint32_t link, info; uint64_t entsize;
} ElfSecSpec;
typedef struct {
    const char *name; uint8_t info, other; uint16_t shndx; uint64_t val, size;
} ElfSymSpec;
typedef struct {
    uint64_t off; uint32_t sym, type; int64_t addend;
} ElfRelaSpec;

static void emit_elf64_obj(const char *path, int be, uint16_t em,
                           const ElfSecSpec *secs, size_t nsecs,
                           const ElfSymSpec *syms, size_t nsyms,
                           const ElfRelaSpec *rels, size_t nrels, uint32_t rel_target_shndx,
                           uint64_t override_sym_entsz, int omit_shstr_nul) {
    Buf f = {0}, shstr = {0}, strtab = {0}, symbuf = {0}, relbuf = {0};
    b_u8(&shstr, 0);
    b_u8(&strtab, 0);
    /* Null sym */
    b_z(&symbuf, 24);
    for (size_t i = 0; i < nsyms; ++i) {
        uint32_t noff = syms[i].name[0] ? b_str(&strtab, syms[i].name) : 0;
        b_u32(&symbuf, noff, be);
        b_u8(&symbuf, syms[i].info);
        b_u8(&symbuf, syms[i].other);
        b_u16(&symbuf, syms[i].shndx, be);
        b_u64(&symbuf, syms[i].val, be);
        b_u64(&symbuf, syms[i].size, be);
    }
    for (size_t i = 0; i < nrels; ++i) {
        b_u64(&relbuf, rels[i].off, be);
        b_u64(&relbuf, ((uint64_t)rels[i].sym << 32) | rels[i].type, be);
        b_u64(&relbuf, (uint64_t)rels[i].addend, be);
    }

    uint32_t *name_offs = (uint32_t *)calloc(nsecs + 5, sizeof(uint32_t));
    for (size_t i = 0; i < nsecs; ++i) name_offs[i] = b_str(&shstr, secs[i].name);
    uint32_t sym_name = b_str(&shstr, ".symtab");
    uint32_t str_name = b_str(&shstr, ".strtab");
    uint32_t rel_name = b_str(&shstr, ".rela.text");
    uint32_t shs_name = b_str(&shstr, ".shstrtab");
    if (omit_shstr_nul && shstr.len > 0) shstr.len--; /* strip trailing NUL */

    b_z(&f, 64); /* ehdr placeholder */
    uint64_t *sec_offs = (uint64_t *)calloc(nsecs + 5, sizeof(uint64_t));
    for (size_t i = 0; i < nsecs; ++i) {
        sec_offs[i] = f.len;
        if (secs[i].type != 8 && secs[i].size > 0) {
            if (secs[i].data) b_app(&f, secs[i].data, (size_t)secs[i].size);
            else b_z(&f, (size_t)secs[i].size);
        }
    }
    while (f.len & 7) b_u8(&f, 0);
    uint64_t sym_off = f.len; b_app(&f, symbuf.d, symbuf.len);
    uint64_t str_off = f.len; b_app(&f, strtab.d, strtab.len);
    uint64_t rel_off = f.len; if (nrels) b_app(&f, relbuf.d, relbuf.len);
    uint64_t shs_off = f.len; b_app(&f, shstr.d, shstr.len);
    while (f.len & 7) b_u8(&f, 0);
    uint64_t shoff = f.len;

    uint32_t sym_shndx = (uint32_t)(1 + nsecs);
    uint32_t str_shndx = sym_shndx + 1;
    uint32_t rel_shndx = nrels ? (str_shndx + 1) : 0;
    uint32_t shs_shndx = nrels ? (rel_shndx + 1) : (str_shndx + 1);
    uint16_t shnum = (uint16_t)(shs_shndx + 1);

    /* shdr 0: NULL */
    b_z(&f, 64);
    for (size_t i = 0; i < nsecs; ++i) {
        b_u32(&f, name_offs[i], be); b_u32(&f, secs[i].type, be);
        b_u64(&f, secs[i].flags, be); b_u64(&f, 0, be);
        b_u64(&f, sec_offs[i], be); b_u64(&f, secs[i].size, be);
        b_u32(&f, secs[i].link, be); b_u32(&f, secs[i].info, be);
        b_u64(&f, secs[i].align ? secs[i].align : 1, be); b_u64(&f, secs[i].entsize, be);
    }
    /* .symtab */
    b_u32(&f, sym_name, be); b_u32(&f, 2, be); b_u64(&f, 0, be); b_u64(&f, 0, be);
    b_u64(&f, sym_off, be); b_u64(&f, symbuf.len, be); b_u32(&f, str_shndx, be); b_u32(&f, 1, be);
    b_u64(&f, 8, be); b_u64(&f, override_sym_entsz ? override_sym_entsz : 24, be);
    /* .strtab */
    b_u32(&f, str_name, be); b_u32(&f, 3, be); b_u64(&f, 0, be); b_u64(&f, 0, be);
    b_u64(&f, str_off, be); b_u64(&f, strtab.len, be); b_u32(&f, 0, be); b_u32(&f, 0, be);
    b_u64(&f, 1, be); b_u64(&f, 0, be);
    /* .rela */
    if (nrels) {
        b_u32(&f, rel_name, be); b_u32(&f, 4, be); b_u64(&f, 0, be); b_u64(&f, 0, be);
        b_u64(&f, rel_off, be); b_u64(&f, relbuf.len, be); b_u32(&f, sym_shndx, be); b_u32(&f, rel_target_shndx, be);
        b_u64(&f, 8, be); b_u64(&f, 24, be);
    }
    /* .shstrtab */
    b_u32(&f, shs_name, be); b_u32(&f, 3, be); b_u64(&f, 0, be); b_u64(&f, 0, be);
    b_u64(&f, shs_off, be); b_u64(&f, shstr.len, be); b_u32(&f, 0, be); b_u32(&f, 0, be);
    b_u64(&f, 1, be); b_u64(&f, 0, be);

    /* Patch ehdr */
    Buf eh = {0};
    uint8_t ident[16] = {0x7f,'E','L','F', 2, (uint8_t)(be ? 2 : 1), 1, 0};
    b_app(&eh, ident, 16);
    b_u16(&eh, 1, be); b_u16(&eh, em, be); b_u32(&eh, 1, be);
    b_u64(&eh, 0, be); b_u64(&eh, 0, be); b_u64(&eh, shoff, be);
    b_u32(&eh, 0, be); b_u16(&eh, 64, be); b_u16(&eh, 0, be); b_u16(&eh, 0, be);
    b_u16(&eh, 64, be); b_u16(&eh, shnum, be); b_u16(&eh, (uint16_t)shs_shndx, be);
    memcpy(f.d, eh.d, 64);

    write_file(path, f.d, f.len);
    free(eh.d); free(sec_offs); free(name_offs);
    free(relbuf.d); free(symbuf.d); free(strtab.d); free(shstr.d); free(f.d);
}

static void emit_ar_hdr(Buf *b, const char *name, size_t sz) {
    char hdr[61];
    snprintf(hdr, sizeof(hdr), "%-16s0           0     0     100644  %-10zu`\n", name, sz);
    b_app(b, hdr, 60);
}

/* Generate all regression fixture objects/archives */
static int cmd_gen(const char *dir) {
    char p[512];

    /* 1. ELF64 x86_64 with GOTPCREL + .bss (tests GOT/.bss page overlap fix) */
    {
        uint8_t code[16] = { 0x48, 0x8b, 0x05, 0,0,0,0, 0xc3 };
        uint8_t data[8]  = { 1,2,3,4,5,6,7,8 };
        ElfSecSpec secs[3] = {
            { ".text", 1, 6, 16, 16, code, 0, 0, 0 },
            { ".data", 1, 3,  8,  8, data, 0, 0, 0 },
            { ".bss",  8, 3, 16, 64, NULL, 0, 0, 0 },
        };
        ElfSymSpec syms[2] = {
            { "_start", 0x12, 0, 1, 0, 16 },
            { "gvar",   0x11, 0, 2, 0, 8  },
        };
        ElfRelaSpec rels[1] = { { 3, 2, 9 /* R_X86_64_GOTPCREL */, -4 } };
        snprintf(p, sizeof(p), "%s/reg_got_bss.o", dir);
        emit_elf64_obj(p, 0, 62, secs, 3, syms, 2, rels, 1, 1, 0, 0);
    }

    /* 2. ELF64 x86_64 with COMMON + .my_text_keep + .dead_sec + custom_entry */
    {
        uint8_t c_entry[8] = { 0x90, 0xc3, 0,0,0,0,0,0 };
        uint8_t c_keep[4]  = { 0xde, 0xad, 0xbe, 0xef };
        uint8_t c_dead[4]  = { 0xba, 0xad, 0xf0, 0x0d };
        ElfSecSpec secs[3] = {
            { ".text",         1, 6, 8, 8, c_entry, 0, 0, 0 },
            { ".my_text_keep", 1, 6, 4, 4, c_keep,  0, 0, 0 },
            { ".dead_sec",     1, 6, 4, 4, c_dead,  0, 0, 0 },
        };
        ElfSymSpec syms[2] = {
            { "custom_entry", 0x12, 0, 1, 0, 8 },
            { "big_common",   0x11, 0, 0xFFF2u /* SHN_COMMON */, 16, 64 },
        };
        snprintf(p, sizeof(p), "%s/reg_script.o", dir);
        emit_elf64_obj(p, 0, 62, secs, 3, syms, 2, NULL, 0, 0, 0, 0);
    }

    /* 3. ELF64 x86_64 TLS with empty .tdata and align-32 .tbss */
    {
        uint8_t code[8] = { 0,0,0,0, 0xc3, 0,0,0 };
        ElfSecSpec secs[3] = {
            { ".text",  1, 6, 16, 8, code, 0, 0, 0 },
            { ".tdata", 1, 0x403, 1, 0, NULL, 0, 0, 0 },
            { ".tbss",  8, 0x403, 32, 12, NULL, 0, 0, 0 },
        };
        ElfSymSpec syms[2] = {
            { "_start", 0x12, 0, 1, 0, 8 },
            { "tls_v",  0x16, 0, 3, 0, 12 },
        };
        ElfRelaSpec rels[1] = { { 0, 2, 23 /* R_X86_64_TPOFF32 */, 0 } };
        snprintf(p, sizeof(p), "%s/reg_tls.o", dir);
        emit_elf64_obj(p, 0, 62, secs, 3, syms, 2, rels, 1, 1, 0, 0);
    }

    /* 4. SPARC64 WDISP16 (bit 14 set in original instruction must be preserved!) */
    {
        /* insn = 0x00C47FFF (bit 14 = 1, d16hi/d16lo garbage); target at +16 => disp = 4 */
        uint8_t code[20] = {
            0x00, 0xC4, 0x7F, 0xFF,
            0x01, 0x00, 0x00, 0x00,
            0x01, 0x00, 0x00, 0x00,
            0x01, 0x00, 0x00, 0x00,
            0x81, 0xC3, 0xE0, 0x08
        };
        ElfSecSpec secs[1] = { { ".text", 1, 6, 4, 20, code, 0, 0, 0 } };
        ElfSymSpec syms[2] = {
            { "_start", 0x12, 0, 1, 0, 20 },
            { "targ",   0x12, 0, 1, 16, 4 },
        };
        ElfRelaSpec rels[1] = { { 0, 2, 40 /* R_SPARC_WDISP16 */, 0 } };
        snprintf(p, sizeof(p), "%s/reg_sparc_wdisp16.o", dir);
        emit_elf64_obj(p, 1, 43 /* EM_SPARCV9 */, secs, 1, syms, 2, rels, 1, 1, 0, 0);
    }

    /* 5. LoongArch64 TLS_LE_HI20 (79) vs TLS_LE_HI20_R (121) + ADD6/SUB6 + ADD/SUB 8/16/24/32/64 (47..56) */
    {
        uint8_t code[40] = { 0 };
        code[8]  = 0xC5; /* upper 2 bits = 0b11, low 6 bits = 5 */
        code[9]  = 0x82; /* upper 2 bits = 0b10, low 6 bits = 2 */
        code[10] = 0x10; /* ADD8(+10) - SUB8(3) = 0x17 */
        code[11] = 0xAA; /* sentinel */
        code[12] = 0x00; code[13] = 0x01; /* 0x0100 + 0x2A - 0x0A = 0x0120 */
        code[14] = 0xBB; code[15] = 0xCC; /* sentinel */
        code[16] = 0x03; code[17] = 0x02; code[18] = 0x01; /* 0x010203 + 0x040506 - 0x000102 = 0x050607 */
        code[19] = 0xEE; /* sentinel: must not be clobbered by 24-bit reloc */
        code[20] = 0x00; code[21] = 0x00; code[22] = 0x00; code[23] = 0x10; /* 0x10000000 + 0x02030405 - 0x00010203 = 0x12020202 */
        code[24] = 0xBE; code[25] = 0xBA; code[26] = 0xFE; code[27] = 0xCA; /* 0xCAFEBABE sentinel: must not be clobbered by ADD32 */
        code[32] = 0x00; code[33] = 0x00; code[34] = 0x00; code[35] = 0x00;
        code[36] = 0x01; code[37] = 0x00; code[38] = 0x00; code[39] = 0x00; /* 0x0000000100000000 + 0x200000010 - 0x5 = 0x000000030000000B */
        uint8_t tdata[0x900];
        memset(tdata, 0, sizeof(tdata));
        ElfSecSpec secs[2] = {
            { ".text",  1, 6,     4, 40,    code,  0, 0, 0 },
            { ".tdata", 1, 0x403, 8, 0x900, tdata, 0, 0, 0 },
        };
        ElfSymSpec syms[3] = {
            { "_start", 0x12, 0, 1, 0, 40 },
            { "tvar",   0x16, 0, 2, 0x880, 4 },
            { "abs10",  0x10, 0, 0xFFF1u /* SHN_ABS */, 10, 0 },
        };
        ElfRelaSpec rels[14] = {
            { 0,  2, 79  /* R_LARCH_TLS_LE_HI20:   0x880 >> 12 = 0 */, 0 },
            { 4,  2, 121 /* R_LARCH_TLS_LE_HI20_R: (0x880+0x800)>>12 = 1 */, 0 },
            { 8,  3, 105 /* R_LARCH_ADD6: (5+10)&63 = 15 => 0xCF */, 0 },
            { 9,  3, 106 /* R_LARCH_SUB6: (2-10)&63 = 56 => 0xB8 */, 0 },
            { 10, 3, 47  /* R_LARCH_ADD8: +10 */, 0 },
            { 10, 3, 52  /* R_LARCH_SUB8: -3  */, -7 },
            { 12, 3, 48  /* R_LARCH_ADD16: +0x2A */, 0x20 },
            { 12, 3, 53  /* R_LARCH_SUB16: -0x0A */, 0 },
            { 16, 3, 49  /* R_LARCH_ADD24: +0x040506 */, 0x040506 - 10 },
            { 16, 3, 54  /* R_LARCH_SUB24: -0x000102 */, 0x000102 - 10 },
            { 20, 3, 50  /* R_LARCH_ADD32: +0x02030405 */, 0x02030405 - 10 },
            { 20, 3, 55  /* R_LARCH_SUB32: -0x00010203 */, 0x00010203 - 10 },
            { 32, 3, 51  /* R_LARCH_ADD64: +0x0000000200000010 */, INT64_C(0x200000010) - 10 },
            { 32, 3, 56  /* R_LARCH_SUB64: -5 */, -5 },
        };
        snprintf(p, sizeof(p), "%s/reg_larch.o", dir);
        emit_elf64_obj(p, 0, 258 /* EM_LOONGARCH */, secs, 2, syms, 3, rels, 14, 1, 0, 0);
    }

    /* 5a. ELF32 AVR R_AVR_7_PCREL (type 2): forward (+6B -> +3w) & backward (-4B -> -2w) + overflow check */
    {
        /* Helper lambda-less minimal ELF32 LE emitter inline for AVR */
        uint8_t code[12] = {
            0x00, 0xF4, /* brsh 0 (R_AVR_7_PCREL -> +8: diff=6, off=3 -> 0xF418) */
            0x01, 0xF4, /* brne 0 (R_AVR_7_PCREL -> +0: diff=-4, off=-2 -> 0xF7F1) */
            0x00, 0x00, 0x00, 0x00, 0x08, 0x95, 0x00, 0x00
        };
        for (int ovf = 0; ovf < 2; ++ovf) {
            Buf f = {0}, shstr = {0}, strtab = {0}, symbuf = {0}, relbuf = {0};
            b_u8(&shstr, 0); b_u8(&strtab, 0);
            b_z(&symbuf, 16); /* NULL sym */
            uint32_t s0 = b_str(&strtab, "_start");
            b_u32(&symbuf, s0, 0); b_u32(&symbuf, 0, 0); b_u32(&symbuf, 12, 0);
            b_u8(&symbuf, 0x12); b_u8(&symbuf, 0); b_u16(&symbuf, 1, 0);
            uint32_t s1 = b_str(&strtab, "targ");
            b_u32(&symbuf, s1, 0); b_u32(&symbuf, ovf ? 130u : 8u, 0); b_u32(&symbuf, 0, 0);
            b_u8(&symbuf, 0x12); b_u8(&symbuf, 0); b_u16(&symbuf, 1, 0);
            /* Rela32 entries: (r_offset, r_info=(sym<<8)|type, r_addend) */
            b_u32(&relbuf, 0u, 0); b_u32(&relbuf, (2u << 8) | 2u /* R_AVR_7_PCREL */, 0); b_u32(&relbuf, 0u, 0);
            if (!ovf) {
                b_u32(&relbuf, 2u, 0); b_u32(&relbuf, (1u << 8) | 2u /* R_AVR_7_PCREL */, 0); b_u32(&relbuf, 0u, 0);
            }
            uint32_t n_text = b_str(&shstr, ".text");
            uint32_t n_sym  = b_str(&shstr, ".symtab");
            uint32_t n_str  = b_str(&shstr, ".strtab");
            uint32_t n_rel  = b_str(&shstr, ".rela.text");
            uint32_t n_shs  = b_str(&shstr, ".shstrtab");
            b_z(&f, 52); /* ELF32 ehdr */
            uint32_t off_text = (uint32_t)f.len; b_app(&f, code, sizeof(code));
            uint32_t off_sym  = (uint32_t)f.len; b_app(&f, symbuf.d, symbuf.len);
            uint32_t off_str  = (uint32_t)f.len; b_app(&f, strtab.d, strtab.len);
            uint32_t off_rel  = (uint32_t)f.len; b_app(&f, relbuf.d, relbuf.len);
            uint32_t off_shs  = (uint32_t)f.len; b_app(&f, shstr.d, shstr.len);
            while (f.len & 3) b_u8(&f, 0);
            uint32_t shoff = (uint32_t)f.len;
            b_z(&f, 40); /* shdr 0 */
            /* 1: .text */
            b_u32(&f, n_text, 0); b_u32(&f, 1, 0); b_u32(&f, 6, 0); b_u32(&f, 0, 0);
            b_u32(&f, off_text, 0); b_u32(&f, sizeof(code), 0); b_u32(&f, 0, 0); b_u32(&f, 0, 0); b_u32(&f, 2, 0); b_u32(&f, 0, 0);
            /* 2: .symtab */
            b_u32(&f, n_sym, 0); b_u32(&f, 2, 0); b_u32(&f, 0, 0); b_u32(&f, 0, 0);
            b_u32(&f, off_sym, 0); b_u32(&f, (uint32_t)symbuf.len, 0); b_u32(&f, 3, 0); b_u32(&f, 1, 0); b_u32(&f, 4, 0); b_u32(&f, 16, 0);
            /* 3: .strtab */
            b_u32(&f, n_str, 0); b_u32(&f, 3, 0); b_u32(&f, 0, 0); b_u32(&f, 0, 0);
            b_u32(&f, off_str, 0); b_u32(&f, (uint32_t)strtab.len, 0); b_u32(&f, 0, 0); b_u32(&f, 0, 0); b_u32(&f, 1, 0); b_u32(&f, 0, 0);
            /* 4: .rela.text */
            b_u32(&f, n_rel, 0); b_u32(&f, 4, 0); b_u32(&f, 0, 0); b_u32(&f, 0, 0);
            b_u32(&f, off_rel, 0); b_u32(&f, (uint32_t)relbuf.len, 0); b_u32(&f, 2, 0); b_u32(&f, 1, 0); b_u32(&f, 4, 0); b_u32(&f, 12, 0);
            /* 5: .shstrtab */
            b_u32(&f, n_shs, 0); b_u32(&f, 3, 0); b_u32(&f, 0, 0); b_u32(&f, 0, 0);
            b_u32(&f, off_shs, 0); b_u32(&f, (uint32_t)shstr.len, 0); b_u32(&f, 0, 0); b_u32(&f, 0, 0); b_u32(&f, 1, 0); b_u32(&f, 0, 0);
            Buf eh = {0};
            uint8_t ident[16] = {0x7f,'E','L','F', 1, 1, 1, 0};
            b_app(&eh, ident, 16);
            b_u16(&eh, 1, 0); b_u16(&eh, 83 /* EM_AVR */, 0); b_u32(&eh, 1, 0);
            b_u32(&eh, 0, 0); b_u32(&eh, 0, 0); b_u32(&eh, shoff, 0); b_u32(&eh, 0, 0);
            b_u16(&eh, 52, 0); b_u16(&eh, 0, 0); b_u16(&eh, 0, 0);
            b_u16(&eh, 40, 0); b_u16(&eh, 6, 0); b_u16(&eh, 5, 0);
            memcpy(f.d, eh.d, 52);
            snprintf(p, sizeof(p), "%s/%s", dir, ovf ? "bad_avr_br7_ovf.o" : "reg_avr_br7.o");
            write_file(p, f.d, f.len);
            free(eh.d); free(relbuf.d); free(symbuf.d); free(strtab.d); free(shstr.d); free(f.d);
        }
    }

    /* 5b. AArch64 AAELF64 ABS32/ABS16 with negative signed values (S=0, A=-4) */
    {
        uint8_t code[8] = { 0 };
        ElfSecSpec secs[1] = { { ".text", 1, 6, 4, 8, code, 0, 0, 0 } };
        ElfSymSpec syms[2] = {
            { "_start",  0x12, 0, 1, 0, 8 },
            { "abs_zero", 0x10, 0, 0xFFF1u /* SHN_ABS */, 0, 0 },
        };
        ElfRelaSpec rels[2] = {
            { 0, 2, 258 /* R_AARCH64_ABS32 */, -4 },
            { 4, 2, 259 /* R_AARCH64_ABS16 */, -4 },
        };
        snprintf(p, sizeof(p), "%s/reg_a64_sabs.o", dir);
        emit_elf64_obj(p, 0, 183 /* EM_AARCH64 */, secs, 1, syms, 2, rels, 2, 1, 0, 0);
    }

    /* 6. Malformed ELF objects (sh_entsize=1, unterminated shstrtab, OOB reloc, AArch64 branch overflow) */
    {
        uint8_t code[4] = { 0xc3, 0, 0, 0 };
        ElfSecSpec secs[1] = { { ".text", 1, 6, 4, 4, code, 0, 0, 0 } };
        ElfSymSpec syms[1] = { { "_start", 0x12, 0, 1, 0, 4 } };
        snprintf(p, sizeof(p), "%s/bad_entsz.o", dir);
        emit_elf64_obj(p, 0, 62, secs, 1, syms, 1, NULL, 0, 0, 1 /* bad sym entsz */, 0);

        snprintf(p, sizeof(p), "%s/bad_nonul.o", dir);
        emit_elf64_obj(p, 0, 62, secs, 1, syms, 1, NULL, 0, 0, 0, 1 /* unterminated shstrtab */);

        ElfRelaSpec oob_rel[1] = { { 2, 1, 2 /* R_X86_64_PC32: 4B at off 2 of 4B sec */, 0 } };
        snprintf(p, sizeof(p), "%s/bad_reloc_oob.o", dir);
        emit_elf64_obj(p, 0, 62, secs, 1, syms, 1, oob_rel, 1, 1, 0, 0);

        /* AArch64 CALL26 overflow: abs symbol at 0x20000000 (>128MiB from 0x400000) */
        uint8_t a64[4] = { 0x00, 0x00, 0x00, 0x94 }; /* bl 0 */
        ElfSecSpec asecs[1] = { { ".text", 1, 6, 4, 4, a64, 0, 0, 0 } };
        ElfSymSpec asyms[2] = {
            { "_start", 0x12, 0, 1, 0, 4 },
            { "far_fn", 0x10, 0, 0xFFF1u, 0x20000000ULL, 0 },
        };
        ElfRelaSpec arels[1] = { { 0, 2, 283 /* R_AARCH64_CALL26 */, 0 } };
        snprintf(p, sizeof(p), "%s/bad_a64_ovf.o", dir);
        emit_elf64_obj(p, 0, 183, asecs, 1, asyms, 2, arels, 1, 1, 0, 0);
    }

    /* 7. Malformed archives (BSD SYMDEF 32-bit overflow, /SYM64/ mul overflow, BSD #1/9999) */
    {
        Buf a = {0};
        b_app(&a, "!<arch>\n", 8);
        uint8_t symdef[12];
        /* tab_bytes = 0xFFFFFFFC -> 4 + tab_bytes + 4 wraps to 4 in 32-bit! */
        symdef[0]=0xFC; symdef[1]=0xFF; symdef[2]=0xFF; symdef[3]=0xFF;
        memset(symdef + 4, 0, 8);
        emit_ar_hdr(&a, "__.SYMDEF", sizeof(symdef));
        b_app(&a, symdef, sizeof(symdef));
        snprintf(p, sizeof(p), "%s/bad_ar_symdef.a", dir);
        write_file(p, a.d, a.len);
        free(a.d);

        Buf a2 = {0};
        b_app(&a2, "!<arch>\n", 8);
        Buf s64 = {0};
        b_u64(&s64, 0x2000000000000001ULL, 1); /* nsym * 8 wraps to 8! */
        b_u64(&s64, 0, 1);
        emit_ar_hdr(&a2, "/SYM64/", s64.len);
        b_app(&a2, s64.d, s64.len);
        snprintf(p, sizeof(p), "%s/bad_ar_sym64.a", dir);
        write_file(p, a2.d, a2.len);
        free(s64.d); free(a2.d);

        Buf a3 = {0};
        b_app(&a3, "!<arch>\n", 8);
        emit_ar_hdr(&a3, "#1/9999", 8);
        b_app(&a3, "12345678", 8);
        snprintf(p, sizeof(p), "%s/bad_ar_bsd_ext.a", dir);
        write_file(p, a3.d, a3.len);
        free(a3.d);
    }

    /* 8. Malformed Mach-O dylib with cyclic export trie */
    {
        Buf d = {0};
        b_u32(&d, 0xFEEDFACFu, 0); b_u32(&d, 0x0100000Cu, 0); b_u32(&d, 0, 0);
        b_u32(&d, 6 /* MH_DYLIB */, 0); b_u32(&d, 1, 0); b_u32(&d, 16, 0);
        b_u32(&d, 0, 0); b_u32(&d, 0, 0);
        /* LC_DYLD_EXPORTS_TRIE at offset 48, size 6 */
        b_u32(&d, 0x80000033u, 0); b_u32(&d, 16, 0); b_u32(&d, 48, 0); b_u32(&d, 6, 0);
        /* Cyclic trie: root(term=0, 1 child, edge="a\0", child_off=0) */
        uint8_t trie[6] = { 0, 1, 'a', 0, 0, 0 };
        b_app(&d, trie, 6);
        snprintf(p, sizeof(p), "%s/bad_cyclic.dylib", dir);
        write_file(p, d.d, d.len);
        free(d.d);
    }

    /* 9. Mach-O ARM64 object testing TLV adjacency, __TEXT,__const fixup, local GOT, -dead_strip, LC_SYMTAB n_sect */
    {
        /* Sections (7):
         *   1: __TEXT,__text        (8B: ret; nop) + POINTER_TO_GOT reloc on local sym
         *   2: __TEXT,__const       (8B: ptr to _main -> must move to __DATA_CONST!)
         *   3: __DATA,__thread_data (8B)
         *   4: __DATA,__data        (8B: deliberately between __thread_data & __thread_bss!)
         *   5: __DATA,__thread_bss  (8B, ZEROFILL)
         *   6: __DATA,__thread_vars (24B: [2] points to tls var in __thread_data)
         *   7: __TEXT,__dead        (8B: unreachable -> must be stripped by -dead_strip!)
         */
        uint8_t s_text[8]  = { 0x00,0x00,0x00,0x90, 0,0,0,0 }; /* adrp x0, __const; ptr_to_got */
        uint8_t s_const[8] = { 0 };
        uint8_t s_tdata[8] = { 0x11,0x22,0x33,0x44, 0,0,0,0 };
        uint8_t s_data[8]  = { 0x55,0x66,0x77,0x88, 0,0,0,0 };
        uint8_t s_tvars[24]= { 0 };
        uint8_t s_dead[8]  = { 0xc0,0x03,0x5f,0xd6, 0,0,0,0 };

        Buf m = {0};
        uint32_t nsects = 7;
        uint32_t seg_sz = 72 + 80 * nsects;
        uint32_t sym_cmd_sz = 24;
        uint32_t cmds_sz = seg_sz + sym_cmd_sz;
        uint32_t data_base = 32 + cmds_sz;
        uint32_t off_text  = data_base;
        uint32_t off_const = off_text + 8;
        uint32_t off_tdata = off_const + 8;
        uint32_t off_data  = off_tdata + 8;
        uint32_t off_tvars = off_data + 8;
        uint32_t off_dead  = off_tvars + 24;
        uint32_t off_rel_text  = off_dead + 8;       /* 2 relocs (16B) */
        uint32_t off_rel_const = off_rel_text + 16;  /* 1 reloc (8B) */
        uint32_t off_rel_tvars = off_rel_const + 8;  /* 1 reloc (8B) */
        uint32_t off_syms      = off_rel_tvars + 8;  /* 4 syms * 16B = 64B */
        uint32_t off_strs      = off_syms + 64;

        Buf st = {0};
        uint32_t n_main  = b_str(&st, "_main");
        uint32_t n_loc   = b_str(&st, "Lloc_data");
        uint32_t n_gdata = b_str(&st, "_gdata");
        uint32_t n_tvar  = b_str(&st, "_tvar_back");

        /* mach_header_64 */
        b_u32(&m, 0xFEEDFACFu, 0); b_u32(&m, 0x0100000Cu, 0); b_u32(&m, 0, 0);
        b_u32(&m, 1 /* MH_OBJECT */, 0); b_u32(&m, 2, 0); b_u32(&m, cmds_sz, 0);
        b_u32(&m, 0, 0); b_u32(&m, 0, 0);
        /* LC_SEGMENT_64 */
        b_u32(&m, 0x19, 0); b_u32(&m, seg_sz, 0); b_fix(&m, "", 16);
        b_u64(&m, 0, 0); b_u64(&m, 72, 0); b_u64(&m, data_base, 0); b_u64(&m, 64, 0);
        b_u32(&m, 7, 0); b_u32(&m, 7, 0); b_u32(&m, nsects, 0); b_u32(&m, 0, 0);
        struct { const char *sec, *seg; uint64_t addr, sz; uint32_t off, al, roff, nr, fl; } scs[7] = {
            { "__text",        "__TEXT", 0,  8, off_text,  2, off_rel_text,  2, 0x80000400u },
            { "__const",       "__TEXT", 8,  8, off_const, 3, off_rel_const, 1, 0x00u },
            { "__thread_data", "__DATA", 16, 8, off_tdata, 3, 0,             0, 0x11u },
            { "__data",        "__DATA", 24, 8, off_data,  3, 0,             0, 0x00u },
            { "__thread_bss",  "__DATA", 32, 8, 0,         3, 0,             0, 0x12u },
            { "__thread_vars", "__DATA", 40,24, off_tvars, 3, off_rel_tvars, 1, 0x13u },
            { "__dead",        "__TEXT", 64, 8, off_dead,  2, 0,             0, 0x80000400u },
        };
        for (int i = 0; i < 7; ++i) {
            b_fix(&m, scs[i].sec, 16); b_fix(&m, scs[i].seg, 16);
            b_u64(&m, scs[i].addr, 0); b_u64(&m, scs[i].sz, 0);
            b_u32(&m, scs[i].off, 0);  b_u32(&m, scs[i].al, 0);
            b_u32(&m, scs[i].roff, 0); b_u32(&m, scs[i].nr, 0);
            b_u32(&m, scs[i].fl, 0);   b_u32(&m, 0, 0); b_u32(&m, 0, 0); b_u32(&m, 0, 0);
        }
        /* LC_SYMTAB */
        b_u32(&m, 2, 0); b_u32(&m, 24, 0);
        b_u32(&m, off_syms, 0); b_u32(&m, 4, 0); b_u32(&m, off_strs, 0); b_u32(&m, (uint32_t)st.len, 0);
        /* Section payloads */
        b_app(&m, s_text, 8); b_app(&m, s_const, 8); b_app(&m, s_tdata, 8);
        b_app(&m, s_data, 8); b_app(&m, s_tvars, 24); b_app(&m, s_dead, 8);
        /* Reloc 0 for __text: offset=0, sym=2 (1-based sec __const), pcrel=1, len=2, extern=0, type=3 (PAGE21) */
        b_u32(&m, 0, 0); b_u32(&m, 2u | (1u<<24) | (2u<<25) | (0u<<27) | (3u<<28), 0);
        /* Reloc 1 for __text: offset=4, sym=1 (Lloc_data, local!), pcrel=1, len=2(4B), extern=1, type=7 (POINTER_TO_GOT) */
        b_u32(&m, 4, 0); b_u32(&m, 1u | (1u<<24) | (2u<<25) | (1u<<27) | (7u<<28), 0);
        /* Reloc for __const: offset=0, sym=0 (_main), pcrel=0, len=3(8B), extern=1, type=0 (UNSIGNED) */
        b_u32(&m, 0, 0); b_u32(&m, 0u | (3u<<25) | (1u<<27) | (0u<<28), 0);
        /* Reloc for __thread_vars: offset=16, sym=3 (_tvar_back), pcrel=0, len=3(8B), extern=1, type=0 (UNSIGNED) */
        b_u32(&m, 16, 0); b_u32(&m, 3u | (3u<<25) | (1u<<27) | (0u<<28), 0);
        /* Symtab (4 nlist_64 entries) */
        /* 0: _main (N_SECT|N_EXT, sect=1, val=0) */
        b_u32(&m, n_main, 0); b_u8(&m, 0x0F); b_u8(&m, 1); b_u16(&m, 0, 0); b_u64(&m, 0, 0);
        /* 1: Lloc_data (N_SECT local, sect=4 (__data), val=24) */
        b_u32(&m, n_loc, 0);  b_u8(&m, 0x0E); b_u8(&m, 4); b_u16(&m, 0, 0); b_u64(&m, 24, 0);
        /* 2: _gdata (N_SECT|N_EXT, sect=4 (__data), val=24) */
        b_u32(&m, n_gdata, 0); b_u8(&m, 0x0F); b_u8(&m, 4); b_u16(&m, 0, 0); b_u64(&m, 24, 0);
        /* 3: _tvar_back (N_SECT|N_EXT, sect=3 (__thread_data), val=16) */
        b_u32(&m, n_tvar, 0); b_u8(&m, 0x0F); b_u8(&m, 3); b_u16(&m, 0, 0); b_u64(&m, 16, 0);
        b_app(&m, st.d, st.len);
        snprintf(p, sizeof(p), "%s/reg_macho.o", dir);
        write_file(p, m.d, m.len);
        free(st.d); free(m.d);
    }

    /* 10. PE/COFF AMD64 object: empty .rdata + .data section numbering + weak alias to import +
     *     weak alias to COMMON + ABS symbol (no DIR64 basereloc) */
    {
        /* Sections: 1=.text (16B), 2=.data (16B)  -- NO .rdata, so .data is PE section #2! */
        uint8_t s_text[16] = { 0xe8, 0,0,0,0, 0xc3, 0,0, 0,0,0,0, 0,0,0,0 };
        /* [0..7]=ABS64, [8..9]=SECTION(.data), [12..15]=ADDR32NB(dvar) with in-place addend -4 */
        uint8_t s_data[16] = { 0,0,0,0,0,0,0,0, 0,0,0,0, 0xFC,0xFF,0xFF,0xFF };
        Buf c = {0};
        uint32_t raw_text = 20 + 2 * 40;
        uint32_t raw_data = raw_text + 16;
        uint32_t rel_text = raw_data + 16; /* 2 relocs * 10B */
        uint32_t rel_data = rel_text + 20; /* 3 relocs * 10B */
        uint32_t sym_off  = rel_data + 30; /* 9 sym slots * 18B */
        Buf st = {0};
        b_u32(&st, 0, 0);
        uint32_t o_exit = (uint32_t)st.len; b_app(&st, "ExitProcess", 12);
        uint32_t o_wimp = (uint32_t)st.len; b_app(&st, "weak_exit_alias", 16);
        uint32_t o_wcom = (uint32_t)st.len; b_app(&st, "weak_comm_alias", 16);
        uint32_t o_comm = (uint32_t)st.len; b_app(&st, "real_comm_sym", 14);
        uint32_t o_abs  = (uint32_t)st.len; b_app(&st, "abs_const_sym", 14);
        uint32_t st_sz = (uint32_t)st.len;
        memcpy(st.d, &st_sz, 4);

        /* COFF header */
        b_u16(&c, 0x8664, 0); b_u16(&c, 2, 0); b_u32(&c, 0, 0);
        b_u32(&c, sym_off, 0); b_u32(&c, 9, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0);
        /* Sec 1: .text */
        b_fix(&c, ".text", 8); b_u32(&c, 0, 0); b_u32(&c, 0, 0);
        b_u32(&c, 16, 0); b_u32(&c, raw_text, 0); b_u32(&c, rel_text, 0);
        b_u32(&c, 0, 0); b_u16(&c, 2, 0); b_u16(&c, 0, 0); b_u32(&c, 0x60000020u, 0);
        /* Sec 2: .data */
        b_fix(&c, ".data", 8); b_u32(&c, 0, 0); b_u32(&c, 0, 0);
        b_u32(&c, 16, 0); b_u32(&c, raw_data, 0); b_u32(&c, rel_data, 0);
        b_u32(&c, 0, 0); b_u16(&c, 3, 0); b_u16(&c, 0, 0); b_u32(&c, 0xC0000040u, 0);
        /* Payloads */
        b_app(&c, s_text, 16); b_app(&c, s_data, 16);
        /* Relocs .text: [0] REL32 weak_exit_alias (sym 2); [1] REL32 weak_comm_alias (sym 4) */
        b_u32(&c, 1, 0); b_u32(&c, 2, 0); b_u16(&c, 4 /* REL32 */, 0);
        b_u32(&c, 8, 0); b_u32(&c, 4, 0); b_u16(&c, 4 /* REL32 */, 0);
        /* Relocs .data: [0] ADDR64 abs_const_sym (sym 7); [1] SECTION dvar (sym 8); [2] ADDR32NB dvar (sym 8) */
        b_u32(&c, 0, 0);  b_u32(&c, 7, 0); b_u16(&c, 1  /* ADDR64 */, 0);
        b_u32(&c, 8, 0);  b_u32(&c, 8, 0); b_u16(&c, 10 /* SECTION */, 0);
        b_u32(&c, 12, 0); b_u32(&c, 8, 0); b_u16(&c, 3  /* ADDR32NB */, 0);
        /* Syms (9 slots):
         * 0: main (EXT, sec=1, val=0)
         * 1: ExitProcess (EXT, sec=0, val=0 -> UNDEF)
         * 2: weak_exit_alias (WEAK_EXTERNAL, naux=1)
         * 3: aux -> tagIndex=1 (ExitProcess)
         * 4: weak_comm_alias (WEAK_EXTERNAL, naux=1)
         * 5: aux -> tagIndex=6 (real_comm_sym)
         * 6: real_comm_sym (EXT, sec=0, val=32 -> COMMON 32B)
         * 7: abs_const_sym (EXT, sec=-1 (0xFFFF), val=0x12345)
         * 8: dvar (EXT, sec=2, val=0)
         */
        b_fix(&c, "main", 8); b_u32(&c, 0, 0); b_u16(&c, 1, 0); b_u16(&c, 0x20, 0); b_u8(&c, 2); b_u8(&c, 0);
        b_u32(&c, 0, 0); b_u32(&c, o_exit, 0); b_u32(&c, 0, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0); b_u8(&c, 2); b_u8(&c, 0);
        b_u32(&c, 0, 0); b_u32(&c, o_wimp, 0); b_u32(&c, 0, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0); b_u8(&c, 105); b_u8(&c, 1);
        b_u32(&c, 1, 0); b_u32(&c, 3, 0); b_z(&c, 10);
        b_u32(&c, 0, 0); b_u32(&c, o_wcom, 0); b_u32(&c, 0, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0); b_u8(&c, 105); b_u8(&c, 1);
        b_u32(&c, 6, 0); b_u32(&c, 3, 0); b_z(&c, 10);
        b_u32(&c, 0, 0); b_u32(&c, o_comm, 0); b_u32(&c, 32, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0); b_u8(&c, 2); b_u8(&c, 0);
        b_u32(&c, 0, 0); b_u32(&c, o_abs, 0); b_u32(&c, 0x12345, 0); b_u16(&c, 0xFFFF, 0); b_u16(&c, 0, 0); b_u8(&c, 2); b_u8(&c, 0);
        b_fix(&c, "dvar", 8); b_u32(&c, 0, 0); b_u16(&c, 2, 0); b_u16(&c, 0, 0); b_u8(&c, 2); b_u8(&c, 0);
        b_app(&c, st.d, st.len);
        snprintf(p, sizeof(p), "%s/reg_pe.obj", dir);
        write_file(p, c.d, c.len);
        free(st.d); free(c.d);
    }

    /* 11. PE/COFF cyclic weak externals (A -> B -> A) must fail cleanly */
    {
        uint8_t s_text[8] = { 0xe8, 0,0,0,0, 0xc3, 0,0 };
        Buf c = {0};
        uint32_t raw_text = 20 + 40;
        uint32_t rel_text = raw_text + 8;
        uint32_t sym_off  = rel_text + 10;
        b_u16(&c, 0x8664, 0); b_u16(&c, 1, 0); b_u32(&c, 0, 0);
        b_u32(&c, sym_off, 0); b_u32(&c, 5, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0);
        b_fix(&c, ".text", 8); b_u32(&c, 0, 0); b_u32(&c, 0, 0);
        b_u32(&c, 8, 0); b_u32(&c, raw_text, 0); b_u32(&c, rel_text, 0);
        b_u32(&c, 0, 0); b_u16(&c, 1, 0); b_u16(&c, 0, 0); b_u32(&c, 0x60000020u, 0);
        b_app(&c, s_text, 8);
        b_u32(&c, 1, 0); b_u32(&c, 1, 0); b_u16(&c, 4, 0); /* REL32 sym 1 (cycA) */
        b_fix(&c, "main", 8); b_u32(&c, 0, 0); b_u16(&c, 1, 0); b_u16(&c, 0x20, 0); b_u8(&c, 2); b_u8(&c, 0);
        b_fix(&c, "cycA", 8); b_u32(&c, 0, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0); b_u8(&c, 105); b_u8(&c, 1);
        b_u32(&c, 3, 0); b_u32(&c, 3, 0); b_z(&c, 10);
        b_fix(&c, "cycB", 8); b_u32(&c, 0, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0); b_u8(&c, 105); b_u8(&c, 1);
        b_u32(&c, 1, 0); b_u32(&c, 3, 0); b_z(&c, 10);
        b_u32(&c, 4, 0);
        snprintf(p, sizeof(p), "%s/bad_pe_cycle.obj", dir);
        write_file(p, c.d, c.len);
        free(c.d);
    }

    /* 12. PE/COFF ARM64 SECREL_LOW12L on 128-bit SIMD ldr q0, [x0, #0x20] */
    {
        /* 0x3DC00800: size=0, V=1(bit26), opc1=1(bit23) => shift=4; imm12=2 (addend = 2<<4 = 0x20)
         * target symbol at sec_off=0x30 => total = 0x50 => imm12 = 0x50 >> 4 = 5 => 0x3DC01400 */
        uint8_t s_text[8] = { 0x00, 0x08, 0xC0, 0x3D, 0xC0, 0x03, 0x5F, 0xD6 };
        uint8_t s_tls[64] = { 0 };
        Buf c = {0};
        uint32_t raw_text = 20 + 2 * 40;
        uint32_t raw_tls  = raw_text + 8;
        uint32_t rel_text = raw_tls + 64;
        uint32_t sym_off  = rel_text + 10;
        b_u16(&c, 0xAA64, 0); b_u16(&c, 2, 0); b_u32(&c, 0, 0);
        b_u32(&c, sym_off, 0); b_u32(&c, 2, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0);
        b_fix(&c, ".text", 8); b_u32(&c, 0, 0); b_u32(&c, 0, 0);
        b_u32(&c, 8, 0); b_u32(&c, raw_text, 0); b_u32(&c, rel_text, 0);
        b_u32(&c, 0, 0); b_u16(&c, 1, 0); b_u16(&c, 0, 0); b_u32(&c, 0x60000020u, 0);
        b_fix(&c, ".tls", 8); b_u32(&c, 0, 0); b_u32(&c, 0, 0);
        b_u32(&c, 64, 0); b_u32(&c, raw_tls, 0); b_u32(&c, 0, 0);
        b_u32(&c, 0, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0); b_u32(&c, 0xC0000040u, 0);
        b_app(&c, s_text, 8); b_app(&c, s_tls, 64);
        b_u32(&c, 0, 0); b_u32(&c, 1, 0); b_u16(&c, 0x000Bu /* SECREL_LOW12L */, 0);
        b_fix(&c, "main", 8); b_u32(&c, 0, 0); b_u16(&c, 1, 0); b_u16(&c, 0x20, 0); b_u8(&c, 2); b_u8(&c, 0);
        b_fix(&c, "tqvar", 8); b_u32(&c, 0x30, 0); b_u16(&c, 2, 0); b_u16(&c, 0, 0); b_u8(&c, 2); b_u8(&c, 0);
        b_u32(&c, 4, 0);
        snprintf(p, sizeof(p), "%s/reg_pe_a64_q.obj", dir);
        write_file(p, c.d, c.len);
        free(c.d);
    }

    /* 13. Two COFF objects with duplicate COMDAT section (second must be discarded) */
    for (int k = 0; k < 2; ++k) {
        uint8_t s_text[8] = { 0xc3,0,0,0,0,0,0,0 };
        uint8_t s_comd[16] = { 0x90,0x90,0x90,0xc3 };
        Buf c = {0};
        uint32_t nsec = (k == 0) ? 2 : 1;
        uint32_t raw0 = 20 + nsec * 40;
        uint32_t sym_off = raw0 + ((k == 0) ? 24 : 16);
        uint32_t nsym = (k == 0) ? 2 : 1;
        b_u16(&c, 0x8664, 0); b_u16(&c, (uint16_t)nsec, 0); b_u32(&c, 0, 0);
        b_u32(&c, sym_off, 0); b_u32(&c, nsym, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0);
        if (k == 0) {
            b_fix(&c, ".text", 8); b_u32(&c, 0, 0); b_u32(&c, 0, 0);
            b_u32(&c, 8, 0); b_u32(&c, raw0, 0); b_u32(&c, 0, 0);
            b_u32(&c, 0, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0); b_u32(&c, 0x60000020u, 0);
        }
        b_fix(&c, ".text$c", 8); b_u32(&c, 0, 0); b_u32(&c, 0, 0);
        b_u32(&c, 16, 0); b_u32(&c, raw0 + ((k == 0) ? 8 : 0), 0); b_u32(&c, 0, 0);
        b_u32(&c, 0, 0); b_u16(&c, 0, 0); b_u16(&c, 0, 0); b_u32(&c, 0x60001020u /* COMDAT */, 0);
        if (k == 0) b_app(&c, s_text, 8);
        b_app(&c, s_comd, 16);
        if (k == 0) {
            b_fix(&c, "main", 8); b_u32(&c, 0, 0); b_u16(&c, 1, 0); b_u16(&c, 0x20, 0); b_u8(&c, 2); b_u8(&c, 0);
            b_fix(&c, "dupfn", 8); b_u32(&c, 0, 0); b_u16(&c, 2, 0); b_u16(&c, 0x20, 0); b_u8(&c, 2); b_u8(&c, 0);
        } else {
            b_fix(&c, "dupfn", 8); b_u32(&c, 0, 0); b_u16(&c, 1, 0); b_u16(&c, 0x20, 0); b_u8(&c, 2); b_u8(&c, 0);
        }
        b_u32(&c, 4, 0);
        snprintf(p, sizeof(p), "%s/reg_comdat_%d.obj", dir, k);
        write_file(p, c.d, c.len);
        free(c.d);
    }

    return 0;
}

static int chk_elf_no_page_overlap(const char *path) {
    size_t len = 0; uint8_t *b = read_file(path, &len);
    if (!b || len < 64) return 1;
    uint64_t phoff = rd64(b + 32, 0);
    uint16_t phent = rd16(b + 54, 0), phnum = rd16(b + 56, 0);
    uint64_t lo[64], hi[64]; int n = 0;
    for (int i = 0; i < phnum && n < 64; ++i) {
        const uint8_t *ph = b + phoff + (size_t)i * phent;
        if (rd32(ph, 0) != 1) continue; /* PT_LOAD */
        uint64_t va = rd64(ph + 16, 0), ms = rd64(ph + 40, 0);
        if (ms == 0) continue;
        lo[n] = va & ~0xFFFULL;
        hi[n] = (va + ms - 1) & ~0xFFFULL;
        n++;
    }
    int rc = (n == 0) ? 1 : 0;
    for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
            if (!(hi[i] < lo[j] || hi[j] < lo[i])) {
                fprintf(stderr, "PT_LOAD page overlap: [0x%llx..0x%llx] vs [0x%llx..0x%llx]\n",
                        (unsigned long long)lo[i], (unsigned long long)hi[i],
                        (unsigned long long)lo[j], (unsigned long long)hi[j]);
                rc = 1;
            }
        }
    }
    free(b); return rc;
}

static int chk_elf_bytes_at_sec(const char *path, int be, const char *sec_name,
                                uint64_t off, uint32_t want_u32, int check_byte) {
    size_t len = 0; uint8_t *b = read_file(path, &len);
    if (!b || len < 52) return 1;
    int is32 = (b[4] == 1);
    if (!is32 && len < 64) { free(b); return 1; }
    uint64_t shoff = is32 ? rd32(b + 32, be) : rd64(b + 40, be);
    uint16_t shent = is32 ? rd16(b + 46, be) : rd16(b + 58, be);
    uint16_t shnum = is32 ? rd16(b + 48, be) : rd16(b + 60, be);
    uint16_t shstr = is32 ? rd16(b + 50, be) : rd16(b + 62, be);
    const uint8_t *ss = b + shoff + (size_t)shstr * shent;
    const char *stab = (const char *)(b + (is32 ? rd32(ss + 16, be) : rd64(ss + 24, be)));
    int rc = 1;
    for (int i = 0; i < shnum; ++i) {
        const uint8_t *sh = b + shoff + (size_t)i * shent;
        const char *nm = stab + rd32(sh, be);
        if (strcmp(nm, sec_name) == 0) {
            uint64_t foff = is32 ? rd32(sh + 16, be) : rd64(sh + 24, be);
            uint64_t sz   = is32 ? rd32(sh + 20, be) : rd64(sh + 32, be);
            if (check_byte == -1) {
                /* Just check section exists and has non-zero size (or size == want_u32) */
                rc = (sz == want_u32) ? 0 : 1;
            } else if (check_byte) {
                uint8_t got = b[foff + off];
                if (got == (uint8_t)want_u32) rc = 0;
                else fprintf(stderr, "%s+%llu: got 0x%02x want 0x%02x\n", sec_name, (unsigned long long)off, got, want_u32);
            } else {
                uint32_t got = rd32(b + foff + off, be);
                if (got == want_u32) rc = 0;
                else fprintf(stderr, "%s+%llu: got 0x%08x want 0x%08x\n", sec_name, (unsigned long long)off, got, want_u32);
            }
            break;
        }
    }
    free(b); return rc;
}

static int chk_elf_tls(const char *path) {
    size_t len = 0; uint8_t *b = read_file(path, &len);
    if (!b || len < 64) return 1;
    uint64_t phoff = rd64(b + 32, 0);
    uint16_t phent = rd16(b + 54, 0), phnum = rd16(b + 56, 0);
    int found = 0; uint64_t tls_al = 0, tls_ms = 0;
    for (int i = 0; i < phnum; ++i) {
        const uint8_t *ph = b + phoff + (size_t)i * phent;
        if (rd32(ph, 0) == 7 /* PT_TLS */) {
            found = 1;
            tls_ms = rd64(ph + 40, 0);
            tls_al = rd64(ph + 48, 0);
        }
    }
    int rc = (found && tls_al == 32 && tls_ms == 12) ? 0 : 1;
    if (rc) fprintf(stderr, "PT_TLS mismatch: found=%d al=%llu ms=%llu\n", found, (unsigned long long)tls_al, (unsigned long long)tls_ms);
    free(b);
    if (rc) return rc;
    /* Also verify TPOFF32 = -32 (0xFFFFFFE0) at .text+0 */
    return chk_elf_bytes_at_sec(path, 0, ".text", 0, 0xFFFFFFE0u, 0);
}

static int chk_macho_reg(const char *path) {
    size_t len = 0; uint8_t *b = read_file(path, &len);
    if (!b || len < 32) return 1;
    uint32_t ncmds = rd32(b + 16, 0);
    size_t pos = 32;
    int tdata_idx = -1, tbss_idx = -1, saw_dead = 0, const_in_dconst = 0, has_got = 0;
    int gdata_sect_ord = -1, sym_gdata_nsect = -1;
    uint32_t symoff = 0, nsyms = 0, stroff = 0;
    int sec_ord = 0;
    for (uint32_t ci = 0; ci < ncmds && pos + 8 <= len; ++ci) {
        uint32_t cmd = rd32(b + pos, 0), sz = rd32(b + pos + 4, 0);
        if (cmd == 0x19) {
            char seg[17]; memcpy(seg, b + pos + 8, 16); seg[16] = 0;
            uint32_t ns = rd32(b + pos + 64, 0);
            for (uint32_t si = 0; si < ns; ++si) {
                sec_ord++;
                const uint8_t *sh = b + pos + 72 + (size_t)si * 80;
                char sn[17], sgn[17];
                memcpy(sn, sh, 16); sn[16] = 0;
                memcpy(sgn, sh + 16, 16); sgn[16] = 0;
                if (strcmp(sn, "__dead") == 0) saw_dead = 1;
                if (strcmp(sn, "__const") == 0 && strcmp(seg, "__DATA_CONST") == 0) const_in_dconst = 1;
                if (strcmp(sn, "__got") == 0 && strcmp(seg, "__DATA_CONST") == 0) has_got = 1;
                if (strcmp(sn, "__data") == 0 && strcmp(seg, "__DATA") == 0) gdata_sect_ord = sec_ord;
                if (strcmp(sn, "__thread_data") == 0) tdata_idx = (int)si;
                if (strcmp(sn, "__thread_bss") == 0)  tbss_idx  = (int)si;
            }
        } else if (cmd == 2) {
            symoff = rd32(b + pos + 8, 0); nsyms = rd32(b + pos + 12, 0); stroff = rd32(b + pos + 16, 0);
        }
        pos += sz;
    }
    for (uint32_t k = 0; k < nsyms; ++k) {
        const uint8_t *nl = b + symoff + (size_t)k * 16;
        const char *nm = (const char *)(b + stroff + rd32(nl, 0));
        if (strcmp(nm, "_gdata") == 0) sym_gdata_nsect = nl[5];
    }
    int rc = 0;
    if (tdata_idx < 0 || tbss_idx != tdata_idx + 1) { fprintf(stderr, "TLV not adjacent: %d vs %d\n", tdata_idx, tbss_idx); rc = 1; }
    if (saw_dead) { fprintf(stderr, "__dead not stripped\n"); rc = 1; }
    if (!const_in_dconst) { fprintf(stderr, "__const not moved to __DATA_CONST\n"); rc = 1; }
    if (!has_got) { fprintf(stderr, "local GOT missing\n"); rc = 1; }
    if (gdata_sect_ord <= 1 || sym_gdata_nsect != gdata_sect_ord) {
        fprintf(stderr, "LC_SYMTAB n_sect mismatch: got %d want %d\n", sym_gdata_nsect, gdata_sect_ord);
        rc = 1;
    }
    free(b); return rc;
}

static int chk_pe_reg(const char *path) {
    size_t len = 0; uint8_t *b = read_file(path, &len);
    if (!b || len < 0x200) return 1;
    uint32_t pe = rd32(b + 0x3c, 0);
    uint16_t nsec = rd16(b + pe + 6, 0);
    uint32_t baserel_rva = rd32(b + pe + 24 + 112 + 5 * 8, 0);
    uint32_t imp_rva = rd32(b + pe + 24 + 112 + 1 * 8, 0);
    uint32_t sh_off = pe + 24 + 240;
    int rc = 0;
    uint32_t data_foff = 0, data_rva = 0, idata_foff = 0, idata_rva = 0;
    for (uint16_t i = 0; i < nsec; ++i) {
        const uint8_t *sh = b + sh_off + (size_t)i * 40;
        if (memcmp(sh, ".data\0\0\0", 8) == 0) { data_rva = rd32(sh + 12, 0); data_foff = rd32(sh + 20, 0); }
        if (memcmp(sh, ".idata\0\0", 8) == 0) { idata_rva = rd32(sh + 12, 0); idata_foff = rd32(sh + 20, 0); }
    }
    if (data_foff == 0 || idata_foff == 0 || imp_rva == 0) { fprintf(stderr, "missing PE sections\n"); free(b); return 1; }
    /* .data+0 must hold 0x12345 (abs symbol), .data+8 == section 2, .data+12 == data_rva - 4 (neg addend ADDR32NB) */
    uint64_t abs_v = rd64(b + data_foff, 0);
    uint16_t sec_n = rd16(b + data_foff + 8, 0);
    uint32_t nb_v  = rd32(b + data_foff + 12, 0);
    if (abs_v != 0x12345ULL) { fprintf(stderr, "ABS64 got 0x%llx\n", (unsigned long long)abs_v); rc = 1; }
    if (baserel_rva != 0) { fprintf(stderr, "unexpected basereloc emitted for ABS symbol\n"); rc = 1; }
    if (sec_n != 2) { fprintf(stderr, "IMAGE_REL_AMD64_SECTION got %u want 2\n", sec_n); rc = 1; }
    if (nb_v != data_rva - 4u) { fprintf(stderr, "IMAGE_REL_AMD64_ADDR32NB(-4) got 0x%x want 0x%x\n", nb_v, data_rva - 4u); rc = 1; }
    /* Exactly 1 import descriptor (KERNEL32.dll), NOT 2 (UNUSED.dll must be omitted!) */
    uint32_t d0_name = rd32(b + idata_foff + 12, 0);
    uint32_t d1_name = rd32(b + idata_foff + 20 + 12, 0);
    if (d0_name == 0 || d1_name != 0) { fprintf(stderr, "unexpected import descriptors: d0=%u d1=%u\n", d0_name, d1_name); rc = 1; }
    else {
        const char *dn = (const char *)(b + idata_foff + (d0_name - idata_rva));
        if (strcmp(dn, "KERNEL32.dll") != 0) { fprintf(stderr, "wrong DLL '%s'\n", dn); rc = 1; }
    }
    free(b); return rc;
}

static int chk_pe_text_u32(const char *path, uint32_t off, uint32_t want) {
    size_t len = 0; uint8_t *b = read_file(path, &len);
    if (!b || len < 0x200) return 1;
    uint32_t pe = rd32(b + 0x3c, 0);
    uint32_t sh_off = pe + 24 + 240;
    uint32_t t_foff = rd32(b + sh_off + 20, 0);
    uint32_t got = rd32(b + t_foff + off, 0);
    int rc = (got == want) ? 0 : 1;
    if (rc) fprintf(stderr, "PE .text+%u got 0x%08x want 0x%08x\n", off, got, want);
    free(b); return rc;
}

static int chk_pe_text_vsz(const char *path, uint32_t want) {
    size_t len = 0; uint8_t *b = read_file(path, &len);
    if (!b || len < 0x200) return 1;
    uint32_t pe = rd32(b + 0x3c, 0);
    uint32_t sh_off = pe + 24 + 240;
    uint32_t vsz = rd32(b + sh_off + 8, 0);
    int rc = (vsz == want) ? 0 : 1;
    if (rc) fprintf(stderr, "PE .text VirtualSize got %u want %u\n", vsz, want);
    free(b); return rc;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    if (strcmp(argv[1], "gen") == 0) return cmd_gen(argv[2]);
    if (strcmp(argv[1], "elf-no-overlap") == 0) return chk_elf_no_page_overlap(argv[2]);
    if (strcmp(argv[1], "elf-u32") == 0 && argc >= 7)
        return chk_elf_bytes_at_sec(argv[2], atoi(argv[3]), argv[4], (uint64_t)strtoull(argv[5], NULL, 0), (uint32_t)strtoul(argv[6], NULL, 0), 0);
    if (strcmp(argv[1], "elf-u8") == 0 && argc >= 7)
        return chk_elf_bytes_at_sec(argv[2], atoi(argv[3]), argv[4], (uint64_t)strtoull(argv[5], NULL, 0), (uint32_t)strtoul(argv[6], NULL, 0), 1);
    if (strcmp(argv[1], "elf-secsz") == 0 && argc >= 6)
        return chk_elf_bytes_at_sec(argv[2], atoi(argv[3]), argv[4], 0, (uint32_t)strtoul(argv[5], NULL, 0), -1);
    if (strcmp(argv[1], "elf-tls") == 0) return chk_elf_tls(argv[2]);
    if (strcmp(argv[1], "macho-reg") == 0) return chk_macho_reg(argv[2]);
    if (strcmp(argv[1], "pe-reg") == 0) return chk_pe_reg(argv[2]);
    if (strcmp(argv[1], "pe-text-u32") == 0 && argc >= 5)
        return chk_pe_text_u32(argv[2], (uint32_t)strtoul(argv[3], NULL, 0), (uint32_t)strtoul(argv[4], NULL, 0));
    if (strcmp(argv[1], "pe-text-vsz") == 0 && argc >= 4)
        return chk_pe_text_vsz(argv[2], (uint32_t)strtoul(argv[3], NULL, 0));
    return 2;
}
EOF
cc -std=c99 -O2 -Wall -Wextra -Werror "$TMP_DIR/ld_reg_tool.c" -o "$REG_TOOL"
"$REG_TOOL" gen "$TMP_DIR"

# 7a. ELF .got + .bss page-overlap check (default layout AND script layout)
cat > "$TMP_DIR/got_bss.ld" << 'EOF'
SECTIONS {
    . = 0x400000;
    .text : { *(.text) }
    .data : { *(.data) }
    .bss (NOLOAD) : { *(.bss) }
}
EOF
if "$PIRLD" "$TMP_DIR/reg_got_bss.o" -o "$TMP_DIR/reg_got_def.elf" 2>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-no-overlap "$TMP_DIR/reg_got_def.elf" 2>>"$TMP_DIR/err.txt" && \
   "$PIRLD" -T "$TMP_DIR/got_bss.ld" "$TMP_DIR/reg_got_bss.o" -o "$TMP_DIR/reg_got_sc.elf" 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-no-overlap "$TMP_DIR/reg_got_sc.elf" 2>>"$TMP_DIR/err.txt"; then
    pass
else
    fail "ELF .got + .bss page-overlap check failed: $(cat "$TMP_DIR/err.txt")"
fi

# 7b. Linker script: ENTRY(), KEEP(*(*text_keep*)), *(COMMON) without NOLOAD, octal, ^ vs |, unary -
cat > "$TMP_DIR/reg_script.ld" << 'EOF'
ENTRY(custom_entry)
SECTIONS {
    . = 0x400000;
    oct_val = 0100;
    prec_val = 1 | 2 ^ 3;
    neg_min = -0x8000000000000000;
    .text : {
        *(.text)
        KEEP(*(*text_keep*))
    }
    .bss : {
        *(COMMON)
    }
}
EOF
if "$PIRLD" -T "$TMP_DIR/reg_script.ld" --gc-sections "$TMP_DIR/reg_script.o" -o "$TMP_DIR/reg_script.elf" 2>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-secsz "$TMP_DIR/reg_script.elf" 0 ".text" 12 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_script.elf" 0 ".text" 8 0xefbeadde 2>>"$TMP_DIR/err.txt"; then
    pass
else
    fail "Linker script KEEP/COMMON/ENTRY/glob regression failed: $(cat "$TMP_DIR/err.txt")"
fi

# 7c. Script PHDRS with empty leading PHDR
cat > "$TMP_DIR/reg_phdrs.ld" << 'EOF'
ENTRY(custom_entry)
PHDRS {
    unused PT_NULL;
    text   PT_LOAD FLAGS(5);
}
SECTIONS {
    .text 0x400000 : {
        *(.text)
        KEEP(*(*text_keep*))
    } :text
}
EOF
if "$PIRLD" -T "$TMP_DIR/reg_phdrs.ld" "$TMP_DIR/reg_script.o" -o "$TMP_DIR/reg_phdrs.elf" 2>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_phdrs.elf" 0 ".text" 8 0xefbeadde 2>>"$TMP_DIR/err.txt"; then
    pass
else
    fail "Script PHDRS with empty leading PHDR failed: $(cat "$TMP_DIR/err.txt")"
fi

# 7d. Unified ELF TLS layout (empty .tdata + align-32 .tbss)
if "$PIRLD" "$TMP_DIR/reg_tls.o" -o "$TMP_DIR/reg_tls.elf" 2>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-tls "$TMP_DIR/reg_tls.elf" 2>>"$TMP_DIR/err.txt"; then
    pass
else
    fail "Unified ELF TLS layout check failed: $(cat "$TMP_DIR/err.txt")"
fi

# 7e. SPARC R_SPARC_WDISP16, LoongArch TLS_LE_HI20/HI20_R + ADD/SUB 6/8/16/24/32/64, AVR R_AVR_7_PCREL, & AAELF64 signed ABS32/ABS16
if "$PIRLD" "$TMP_DIR/reg_sparc_wdisp16.o" -o "$TMP_DIR/reg_sparc.elf" 2>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_sparc.elf" 1 ".text" 0 0x00C44004 2>>"$TMP_DIR/err.txt" && \
   "$PIRLD" "$TMP_DIR/reg_larch.o" -o "$TMP_DIR/reg_larch.elf" 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_larch.elf" 0 ".text" 0  0x00000000 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_larch.elf" 0 ".text" 4  0x00000020 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u8  "$TMP_DIR/reg_larch.elf" 0 ".text" 8  0xCF       2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u8  "$TMP_DIR/reg_larch.elf" 0 ".text" 9  0xB8       2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u8  "$TMP_DIR/reg_larch.elf" 0 ".text" 10 0x17       2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u8  "$TMP_DIR/reg_larch.elf" 0 ".text" 11 0xAA       2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_larch.elf" 0 ".text" 12 0xCCBB0120 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_larch.elf" 0 ".text" 16 0xEE050607 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_larch.elf" 0 ".text" 20 0x12020202 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_larch.elf" 0 ".text" 24 0xCAFEBABE 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_larch.elf" 0 ".text" 32 0x0000000B 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_larch.elf" 0 ".text" 36 0x00000003 2>>"$TMP_DIR/err.txt" && \
   "$PIRLD" "$TMP_DIR/reg_avr_br7.o" -o "$TMP_DIR/reg_avr_br7.elf" 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_avr_br7.elf" 0 ".text" 0 0xF7F1F418 2>>"$TMP_DIR/err.txt" && \
   "$PIRLD" "$TMP_DIR/reg_a64_sabs.o" -o "$TMP_DIR/reg_a64_sabs.elf" 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_a64_sabs.elf" 0 ".text" 0 0xFFFFFFFC 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" elf-u32 "$TMP_DIR/reg_a64_sabs.elf" 0 ".text" 4 0x0000FFFC 2>>"$TMP_DIR/err.txt"; then
    pass
else
    fail "SPARC WDISP16 / LoongArch / AVR / AAELF64 reloc regression failed: $(cat "$TMP_DIR/err.txt")"
fi

# 7f. Mach-O TLV adjacency, __TEXT,__const -> __DATA_CONST, local GOT, LC_SYMTAB n_sect, -dead_strip, .tbd re-exports:
cat > "$TMP_DIR/reg_test.tbd" << 'EOF'
--- !tapi-tbd
tbd-version: 4
targets: [ arm64-macos, x86_64-macos ]
install-name: '/usr/lib/libSystem.B.dylib'
exports:
  - targets: [ arm64-macos, x86_64-macos ]
    symbols: [ _printf ]
    re-exports:
      - '/usr/lib/system/libsystem_c.dylib'
...
EOF
if "$PIRLD" -arch arm64 -dead_strip -e main "$TMP_DIR/reg_macho.o" "$TMP_DIR/reg_test.tbd" -o "$TMP_DIR/reg_macho.out" 2>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" macho-reg "$TMP_DIR/reg_macho.out" 2>>"$TMP_DIR/err.txt"; then
    pass
else
    fail "Mach-O TLV/GOT/const/n_sect/dead_strip regression failed: $(cat "$TMP_DIR/err.txt")"
fi

# 7g. PE weak alias to import/COMMON, precomputed section numbers, ABS no basereloc, unused DLL omitted, ARM64 q-reg SECREL_LOW12L, COMDAT discard
if "$PIRLD" /OUT:"$TMP_DIR/reg_pe.exe" /ENTRY:main \
        --dll-import=KERNEL32.dll:ExitProcess --dll-import=UNUSED.dll:GhostSym \
        "$TMP_DIR/reg_pe.obj" 2>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" pe-reg "$TMP_DIR/reg_pe.exe" 2>>"$TMP_DIR/err.txt" && \
   "$PIRLD" /OUT:"$TMP_DIR/reg_pe_a64.exe" /ENTRY:main "$TMP_DIR/reg_pe_a64_q.obj" 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" pe-text-u32 "$TMP_DIR/reg_pe_a64.exe" 0 0x3DC01400 2>>"$TMP_DIR/err.txt" && \
   "$PIRLD" /OUT:"$TMP_DIR/reg_comdat.exe" /ENTRY:main "$TMP_DIR/reg_comdat_0.obj" "$TMP_DIR/reg_comdat_1.obj" 2>>"$TMP_DIR/err.txt" && \
   "$REG_TOOL" pe-text-vsz "$TMP_DIR/reg_comdat.exe" 24 2>>"$TMP_DIR/err.txt"; then
    pass
else
    fail "PE weak-alias/secnum/ABS/ARM64-SECREL/COMDAT regression failed: $(cat "$TMP_DIR/err.txt")"
fi

# 7h. Archive entry seeding (entry symbol _start lives only inside archive)
rm -f "$TMP_DIR/reg_entry_only.a"
ar rcS "$TMP_DIR/reg_entry_only.a" "$TMP_DIR/c_rv64.o" "$TMP_DIR/u_rv64.o" 2>/dev/null || \
    ar rcs "$TMP_DIR/reg_entry_only.a" "$TMP_DIR/c_rv64.o" "$TMP_DIR/u_rv64.o"
if "$PIRLD" "$TMP_DIR/reg_entry_only.a" -o "$TMP_DIR/reg_entry_only.elf" 2>"$TMP_DIR/err.txt" && \
   "$CHK_BIN" elf "$TMP_DIR/reg_entry_only.elf" 2 1 243 2>>"$TMP_DIR/err.txt"; then
    pass
else
    fail "Archive entry seeding regression failed: $(cat "$TMP_DIR/err.txt")"
fi

# 7i. Malformed/truncated object, archive, cyclic weak, cyclic export trie, and reloc overflow bounds checks under ASan/UBSan
for bad in bad_entsz.o bad_reloc_oob.o bad_a64_ovf.o bad_avr_br7_ovf.o bad_ar_symdef.a bad_ar_sym64.a bad_ar_bsd_ext.a bad_cyclic.dylib bad_pe_cycle.obj; do
    if "$PIRLD" "$TMP_DIR/$bad" -o "$TMP_DIR/bad_out.bin" 2>"$TMP_DIR/bad.err"; then
        fail "expected failure on malformed input $bad, but pirld succeeded"
    else
        pass
    fi
done
# Unterminated shstrtab must NOT crash/ASan-abort (should link cleanly with bounded pir_strtab_dup)
if "$PIRLD" "$TMP_DIR/bad_nonul.o" -o "$TMP_DIR/bad_nonul.elf" 2>"$TMP_DIR/err.txt"; then
    pass
else
    fail "unterminated shstrtab object failed unexpectedly: $(cat "$TMP_DIR/err.txt")"
fi

# 7j. --wrap=<sym> redirects undefined refs to __wrap_<sym> and __real_<sym> to <sym>
cat > "$TMP_DIR/wrap_caller.pir" << 'EOF'
.target "x86_64-unknown-linux-gnu"
.proc extern @callee () : i32, cc "c"
.proc export @_start () : i32, cc "c"
entry:
    %r = call @callee()
    ret %r
.endproc
EOF
cat > "$TMP_DIR/wrap_real.pir" << 'EOF'
.target "x86_64-unknown-linux-gnu"
.proc export @callee () : i32, cc "c"
entry:
    ret 30
.endproc
EOF
cat > "$TMP_DIR/wrap_impl.pir" << 'EOF'
.target "x86_64-unknown-linux-gnu"
.proc extern @__real_callee () : i32, cc "c"
.proc export @__wrap_callee () : i32, cc "c"
entry:
    %v = call @__real_callee()
    %r = add.i32 %v, 12
    ret %r
.endproc
EOF
if "$PIRC" --target=x86_64-unknown-linux-gnu -O2 --direct-obj -c "$TMP_DIR/wrap_caller.pir" -o "$TMP_DIR/wrap_caller.o" && \
   "$PIRC" --target=x86_64-unknown-linux-gnu -O2 --direct-obj -c "$TMP_DIR/wrap_real.pir"   -o "$TMP_DIR/wrap_real.o" && \
   "$PIRC" --target=x86_64-unknown-linux-gnu -O2 --direct-obj -c "$TMP_DIR/wrap_impl.pir"   -o "$TMP_DIR/wrap_impl.o" && \
   "$PIRLD" --wrap=callee "$TMP_DIR/wrap_caller.o" "$TMP_DIR/wrap_real.o" "$TMP_DIR/wrap_impl.o" -o "$TMP_DIR/wrap_test.elf" 2>"$TMP_DIR/err.txt"; then
    pass
else
    fail "ELF --wrap=callee link failed: $(cat "$TMP_DIR/err.txt")"
fi
if [ "$PIR_HOST_OS" = "Darwin" ] && [ -n "$SDK_PATH" ]; then
    cat > "$TMP_DIR/mac_wrap_caller.pir" << 'EOF'
.target "aarch64-apple-darwin"
.proc extern @callee () : i32, cc "c"
.proc export @main () : i32, cc "c"
entry:
    %r = call @callee()
    ret %r
.endproc
EOF
    cat > "$TMP_DIR/mac_wrap_real.pir" << 'EOF'
.target "aarch64-apple-darwin"
.proc export @callee () : i32, cc "c"
entry:
    ret 30
.endproc
EOF
    cat > "$TMP_DIR/mac_wrap_impl.pir" << 'EOF'
.target "aarch64-apple-darwin"
.proc extern @__real_callee () : i32, cc "c"
.proc export @__wrap_callee () : i32, cc "c"
entry:
    %v = call @__real_callee()
    %r = add.i32 %v, 12
    ret %r
.endproc
EOF
    if "$PIRC" --target=aarch64-apple-darwin -O2 --direct-obj -c "$TMP_DIR/mac_wrap_caller.pir" -o "$TMP_DIR/mac_wrap_caller.o" && \
       "$PIRC" --target=aarch64-apple-darwin -O2 --direct-obj -c "$TMP_DIR/mac_wrap_real.pir"   -o "$TMP_DIR/mac_wrap_real.o" && \
       "$PIRC" --target=aarch64-apple-darwin -O2 --direct-obj -c "$TMP_DIR/mac_wrap_impl.pir"   -o "$TMP_DIR/mac_wrap_impl.o" && \
       "$PIRLD" -arch arm64 -syslibroot "$SDK_PATH" -lSystem --wrap=_callee \
           "$TMP_DIR/mac_wrap_caller.o" "$TMP_DIR/mac_wrap_real.o" "$TMP_DIR/mac_wrap_impl.o" \
           -o "$TMP_DIR/mac_wrap_test" 2>"$TMP_DIR/err.txt"; then
        set +e
        "$TMP_DIR/mac_wrap_test"
        wrc=$?
        set -e
        if [ "$wrc" -eq 42 ]; then pass
        else fail "Mach-O --wrap=_callee returned $wrc (expected 42)"; fi
    else
        fail "Mach-O --wrap=_callee link failed: $(cat "$TMP_DIR/err.txt")"
    fi
fi

echo "=== PIR Universal Linker Gate: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
