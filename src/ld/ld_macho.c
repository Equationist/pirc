/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mach-O 64-bit Linker Plugin (macOS ARM64 & x86-64):
 *   - Reads Mach-O 64 MH_OBJECT (.o), .a archives, Apple .tbd v4 stubs, and .dylib exports
 *   - Synthesizes __TEXT,__stubs, __DATA_CONST,__got, __DATA,__thread_ptrs
 *   - Resolves all ARM64 & x86-64 Mach-O relocations (including SUBTRACTOR/ADDEND/TLV)
 *   - Emits PIE MH_EXECUTE with LC_DYLD_CHAINED_FIXUPS, LC_DYLD_EXPORTS_TRIE, LC_MAIN,
 *     LC_LOAD_DYLIB, LC_SYMTAB, LC_DYSYMTAB, LC_UUID, LC_BUILD_VERSION
 *   - Built-in C99 SHA-256 ad-hoc LC_CODE_SIGNATURE (runs natively on Apple Silicon!)
 */

#include "ld/ld.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Minimal Self-Contained C99 SHA-256 (for Ad-Hoc macOS Code Signature)
 * ========================================================================= */

static uint32_t sha_rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }

static void sha256_block(uint32_t st[8], const uint8_t blk[64]) {
    static const uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffaU, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = pir_buf_read_u32(blk + (size_t)i * 4u, true);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = sha_rotr(w[i - 15], 7u) ^ sha_rotr(w[i - 15], 18u) ^ (w[i - 15] >> 3u);
        uint32_t s1 = sha_rotr(w[i - 2], 17u) ^ sha_rotr(w[i - 2], 19u) ^ (w[i - 2] >> 10u);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1  = sha_rotr(e, 6u) ^ sha_rotr(e, 11u) ^ sha_rotr(e, 25u);
        uint32_t ch  = (e & f) ^ ((~e) & g);
        uint32_t t1  = h + S1 + ch + K[i] + w[i];
        uint32_t S0  = sha_rotr(a, 2u) ^ sha_rotr(a, 13u) ^ sha_rotr(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2  = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

static void sha256_hash(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint32_t st[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    size_t pos = 0u;
    while (pos + 64u <= len) {
        sha256_block(st, data + pos);
        pos += 64u;
    }
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    size_t rem = len - pos;
    if (rem > 0u) memcpy(tail, data + pos, rem);
    tail[rem] = 0x80u;
    size_t total = (rem + 9u <= 64u) ? 64u : 128u;
    pir_buf_patch_u64(tail + total - 8u, (uint64_t)len * 8u, true);
    sha256_block(st, tail);
    if (total == 128u) sha256_block(st, tail + 64u);
    for (int i = 0; i < 8; ++i) pir_buf_patch_u32(out + (size_t)i * 4u, st[i], true);
}

/* =========================================================================
 * Apple .tbd v4 Stub Parser & Mach-O .dylib Export Trie Reader
 * ========================================================================= */

static bool tbd_target_matches(const char *tlist, size_t tlen, bool is_arm64) {
    const char *needle = is_arm64 ? "arm64" : "x86_64";
    size_t nlen = strlen(needle);
    for (size_t i = 0u; i + nlen <= tlen; ++i) {
        if (memcmp(tlist + i, needle, nlen) == 0) return true;
    }
    return false;
}

bool pir_ld_macho_load_tbd(PirLdCtx *ctx, const char *path, const uint8_t *raw, size_t len) {
    (void)path;
    bool is_arm64 = (ctx->macho_cputype == MACHO_CPU_TYPE_ARM64) ||
                    (ctx->macho_cputype == 0u && ctx->arch_name &&
                     (strcmp(ctx->arch_name, "arm64") == 0 || strcmp(ctx->arch_name, "aarch64") == 0));
    if (ctx->macho_cputype == 0u && !ctx->arch_name) {
#if defined(__aarch64__)
        is_arm64 = true;
#endif
    }

    const char *s = (const char *)raw;
    size_t pos = 0u;
    uint32_t root_dylib = UINT32_MAX;
    uint32_t cur_dylib  = UINT32_MAX;
    bool in_exports     = false;
    bool target_ok      = true;
    bool in_symbols     = false;

    while (pos < len) {
        size_t lstart = pos;
        while (pos < len && s[pos] != '\n') pos++;
        size_t llen = pos - lstart;
        if (pos < len && s[pos] == '\n') pos++;
        while (llen > 0u && (s[lstart + llen - 1u] == '\r' || s[lstart + llen - 1u] == ' ')) llen--;

        const char *line = s + lstart;
        if (llen >= 3u && memcmp(line, "---", 3u) == 0) {
            in_exports = false;
            in_symbols = false;
            target_ok  = true;
            cur_dylib  = (root_dylib != UINT32_MAX) ? root_dylib : UINT32_MAX;
            continue;
        }
        /* Top-level install-name: */
        if (llen > 13u && memcmp(line, "install-name:", 13u) == 0) {
            const char *v = line + 13u;
            size_t vl = llen - 13u;
            while (vl > 0u && (*v == ' ' || *v == '\t' || *v == '\'' || *v == '"')) { v++; vl--; }
            while (vl > 0u && (v[vl - 1u] == ' ' || v[vl - 1u] == '\'' || v[vl - 1u] == '"')) vl--;
            char *iname = pir_ld_strndup(v, vl);
            /* If this is the first document, make it root_dylib (e.g. /usr/lib/libSystem.B.dylib).
             * Sub-documents with parent-umbrella re-export through root_dylib! */
            if (root_dylib == UINT32_MAX) {
                root_dylib = pir_ld_add_dylib(ctx, iname, 0x054F0000u, 0x00010000u);
                cur_dylib  = root_dylib;
            }
            free(iname);
            continue;
        }
        if ((llen >= 8u && memcmp(line, "exports:", 8u) == 0) ||
            (llen >= 10u && memcmp(line, "reexports:", 10u) == 0)) {
            in_exports = true;
            in_symbols = false;
            target_ok  = false;
            continue;
        }
        if (llen > 0u && line[0] != ' ' && line[0] != '\t' && line[0] != '-') {
            in_exports = false;
            in_symbols = false;
            continue;
        }
        if (!in_exports) continue;

        /* Skip leading whitespace */
        size_t ind = 0u;
        while (ind < llen && (line[ind] == ' ' || line[ind] == '\t')) ind++;
        const char *t = line + ind;
        size_t tl = llen - ind;

        if (tl > 10u && memcmp(t, "- targets:", 10u) == 0) {
            in_symbols = false;
            /* Collect entire [...] bracket block (may span multiple lines) */
            size_t bpos = lstart + ind + 10u;
            while (bpos < len && s[bpos] != '[') bpos++;
            size_t bend = bpos;
            while (bend < len && s[bend] != ']') bend++;
            target_ok = (bpos < len && bend < len)
                        ? tbd_target_matches(s + bpos, bend - bpos, is_arm64) : false;
            if (bend < len && bend > pos) {
                pos = bend + 1u;
                while (pos < len && s[pos] != '\n') pos++;
                if (pos < len) pos++;
            }
            continue;
        }
        if (tl >= 8u && memcmp(t, "symbols:", 8u) == 0) {
            in_symbols = true;
            /* Fall through to parse symbols on this line after '[' */
            t += 8u;
            tl -= 8u;
        } else if (tl >= 13u && memcmp(t, "weak-symbols:", 13u) == 0) {
            in_symbols = true;
            t += 13u;
            tl -= 13u;
        } else if (tl >= 21u && memcmp(t, "thread-local-symbols:", 21u) == 0) {
            in_symbols = true;
            t += 21u;
            tl -= 21u;
        } else if ((tl >= 13u && memcmp(t, "objc-classes:", 13u) == 0) ||
                   (tl >= 11u && memcmp(t, "objc-ivars:", 11u) == 0) ||
                   (tl >= 14u && memcmp(t, "objc-eh-types:", 14u) == 0) ||
                   (tl >= 11u && memcmp(t, "re-exports:", 11u) == 0)) {
            in_symbols = false;
            continue;
        }
        if (!in_symbols || !target_ok || cur_dylib == UINT32_MAX) continue;

        /* Extract comma/bracket-delimited symbol names */
        size_t k = 0u;
        while (k < tl) {
            while (k < tl && (t[k] == ' ' || t[k] == '\t' || t[k] == '[' || t[k] == ',')) k++;
            if (k >= tl) break;
            if (t[k] == ']') { in_symbols = false; break; }
            bool quoted = (t[k] == '\'' || t[k] == '"');
            char q = quoted ? t[k++] : '\0';
            size_t st = k;
            if (quoted) {
                while (k < tl && t[k] != q) k++;
            } else {
                while (k < tl && t[k] != ',' && t[k] != ']' && t[k] != ' ' && t[k] != '\t') k++;
            }
            if (k > st) {
                char *sym = pir_ld_strndup(t + st, k - st);
                /* Ignore Objective-C / Swift / $ld$ special directives */
                if (sym[0] != '$') {
                    pir_ld_add_dylib_export(ctx, sym, cur_dylib, 0u, false, false);
                }
                free(sym);
            }
            if (quoted && k < tl && t[k] == q) k++;
        }
    }
    return true;
}

static uint64_t read_uleb(const uint8_t *p, const uint8_t *end, const uint8_t **next) {
    uint64_t res = 0u;
    unsigned shift = 0u;
    while (p < end) {
        uint8_t b = *p++;
        res |= (uint64_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) break;
        shift += 7u;
        if (shift >= 64u) break;
    }
    *next = p;
    return res;
}

static void walk_export_trie(PirLdCtx *ctx, uint32_t dylib_idx,
                             const uint8_t *base, const uint8_t *end,
                             size_t off, char *pfx, size_t pfx_len, size_t pfx_cap,
                             unsigned depth) {
    if (depth >= 64u || off >= (size_t)(end - base)) return;
    const uint8_t *p = base + off;
    uint64_t term_sz = read_uleb(p, end, &p);
    if (term_sz > (uint64_t)(end - p)) return;
    if (term_sz > 0u) {
        pfx[pfx_len] = '\0';
        pir_ld_add_dylib_export(ctx, pfx, dylib_idx, 0u, false, false);
        p += (size_t)term_sz;
    }
    if (p >= end) return;
    uint8_t nchildren = *p++;
    for (uint8_t i = 0u; i < nchildren && p < end; ++i) {
        const void *nul = memchr(p, '\0', (size_t)(end - p));
        if (!nul) return;
        const char *edge = (const char *)p;
        size_t elen = (size_t)((const uint8_t *)nul - p);
        p += elen + 1u;
        if (p >= end) return;
        uint64_t child_off = read_uleb(p, end, &p);
        if (pfx_len + elen + 1u < pfx_cap) {
            memcpy(pfx + pfx_len, edge, elen);
            walk_export_trie(ctx, dylib_idx, base, end, (size_t)child_off,
                             pfx, pfx_len + elen, pfx_cap, depth + 1u);
        }
    }
}

bool pir_ld_macho_load_dylib(PirLdCtx *ctx, const char *path, const uint8_t *raw, size_t len) {
    if (len < 32u || pir_buf_read_u32(raw, false) != MACHO_MAGIC_64) return false;
    uint32_t ncmds = pir_buf_read_u32(raw + 16u, false);
    char *install_name_dup = NULL;
    uint32_t cur_ver = 0x00010000u, cmp_ver = 0x00010000u;
    uint32_t trie_off = 0u, trie_sz = 0u;

    size_t pos = 32u;
    for (uint32_t i = 0u; i < ncmds && pir_range_ok(len, (uint64_t)pos, 8u); ++i) {
        uint32_t cmd = pir_buf_read_u32(raw + pos, false);
        uint32_t sz  = pir_buf_read_u32(raw + pos + 4u, false);
        if (sz < 8u || !pir_range_ok(len, (uint64_t)pos, (uint64_t)sz)) break;
        if (cmd == MACHO_LC_ID_DYLIB && sz >= 24u) {
            uint32_t noff = pir_buf_read_u32(raw + pos + 8u, false);
            cur_ver = pir_buf_read_u32(raw + pos + 16u, false);
            cmp_ver = pir_buf_read_u32(raw + pos + 20u, false);
            if (noff < sz) {
                free(install_name_dup);
                install_name_dup = pir_strtab_dup(raw + pos, (size_t)sz, (size_t)noff);
            }
        } else if (cmd == MACHO_LC_DYLD_EXPORTS_TRIE && sz >= 16u) {
            trie_off = pir_buf_read_u32(raw + pos + 8u, false);
            trie_sz  = pir_buf_read_u32(raw + pos + 12u, false);
        } else if (cmd == MACHO_LC_DYLD_INFO_ONLY && sz >= 48u && trie_sz == 0u) {
            trie_off = pir_buf_read_u32(raw + pos + 40u, false);
            trie_sz  = pir_buf_read_u32(raw + pos + 44u, false);
        }
        pos += sz;
    }

    const char *install_name = (install_name_dup && install_name_dup[0]) ? install_name_dup : path;
    uint32_t didx = pir_ld_add_dylib(ctx, install_name, cur_ver, cmp_ver);
    free(install_name_dup);
    if (trie_sz > 0u && pir_range_ok(len, (uint64_t)trie_off, (uint64_t)trie_sz)) {
        char buf[1024];
        walk_export_trie(ctx, didx, raw + trie_off, raw + trie_off + trie_sz, 0u, buf, 0u, sizeof(buf), 0u);
    }
    return true;
}

/* =========================================================================
 * Mach-O 64-bit Relocatable Object Parser (MH_OBJECT)
 * ========================================================================= */

bool pir_ld_macho_parse_obj(PirLdCtx *ctx, PirLdObj *obj) {
    const uint8_t *raw = obj->raw;
    size_t len = obj->raw_len;
    if (len < 32u || pir_buf_read_u32(raw, false) != MACHO_MAGIC_64) {
        pir_ld_error(ctx, "'%s': invalid Mach-O 64 header", obj->path);
        return false;
    }
    uint32_t cputype    = pir_buf_read_u32(raw + 4u, false);
    uint32_t cpusubtype = pir_buf_read_u32(raw + 8u, false);
    uint32_t filetype   = pir_buf_read_u32(raw + 12u, false);
    uint32_t ncmds      = pir_buf_read_u32(raw + 16u, false);

    if (filetype != MACHO_MH_OBJECT) {
        pir_ld_error(ctx, "'%s': expected Mach-O MH_OBJECT (got filetype %u)", obj->path, filetype);
        return false;
    }
    if (cputype != MACHO_CPU_TYPE_ARM64 && cputype != MACHO_CPU_TYPE_X86_64) {
        pir_ld_error(ctx, "'%s': unsupported Mach-O CPU type 0x%x", obj->path, cputype);
        return false;
    }
    if (ctx->macho_cputype == 0u) {
        ctx->is_64            = true;
        ctx->is_be            = false;
        ctx->macho_cputype    = cputype;
        ctx->macho_cpusubtype = cpusubtype;
    } else if (ctx->macho_cputype != cputype) {
        pir_ld_error(ctx, "'%s': mixed Mach-O CPU architectures", obj->path);
        return false;
    }

    uint32_t symoff = 0u, nsyms = 0u, stroff = 0u, strsize = 0u;
    size_t pos = 32u;
    for (uint32_t ci = 0u; ci < ncmds && pir_range_ok(len, (uint64_t)pos, 8u); ++ci) {
        uint32_t cmd = pir_buf_read_u32(raw + pos, false);
        uint32_t sz  = pir_buf_read_u32(raw + pos + 4u, false);
        if (sz < 8u || !pir_range_ok(len, (uint64_t)pos, (uint64_t)sz)) break;

        if (cmd == MACHO_LC_SEGMENT_64 && sz >= 72u) {
            if (obj->secs != NULL) {
                pir_ld_error(ctx, "'%s': multiple LC_SEGMENT_64 commands in MH_OBJECT", obj->path);
                return false;
            }
            uint32_t nsects = pir_buf_read_u32(raw + pos + 64u, false);
            uint64_t sec_bytes = 0u;
            if (!pir_mul_u64_ok((uint64_t)nsects, 80u, &sec_bytes) ||
                !pir_range_ok((size_t)sz, 72u, sec_bytes)) {
                pir_ld_error(ctx, "'%s': truncated LC_SEGMENT_64", obj->path);
                return false;
            }
            obj->sec_len = nsects;
            obj->secs    = (PirLdInSec *)calloc(nsects ? nsects : 1u, sizeof(PirLdInSec));
            if (!obj->secs) abort();

            for (uint32_t si = 0u; si < nsects; ++si) {
                const uint8_t *sh = raw + pos + 72u + (size_t)si * 80u;
                char sectname[17], segname[17];
                memcpy(sectname, sh + 0u, 16u); sectname[16] = '\0';
                memcpy(segname,  sh + 16u, 16u); segname[16] = '\0';
                uint64_t addr   = pir_buf_read_u64(sh + 32u, false);
                uint64_t size   = pir_buf_read_u64(sh + 40u, false);
                uint32_t offset = pir_buf_read_u32(sh + 48u, false);
                uint32_t align  = pir_buf_read_u32(sh + 52u, false);
                uint32_t reloff = pir_buf_read_u32(sh + 56u, false);
                uint32_t nreloc = pir_buf_read_u32(sh + 60u, false);
                uint32_t flags  = pir_buf_read_u32(sh + 64u, false);
                uint32_t stype  = flags & 0xFFu;

                PirLdInSec *s = &obj->secs[si];
                s->name       = pir_ld_strdup(sectname);
                s->seg_name   = pir_ld_strdup(segname);
                s->size       = size;
                s->align      = (align < 31u) ? (UINT64_C(1) << align) : 1u;
                s->src_vmaddr = addr;
                s->fmt_type   = stype;
                s->fmt_flags  = flags;
                s->orig_idx   = si + 1u; /* 1-based n_sect */
                s->out_sec    = -1;

                uint32_t fl = LD_SEC_ALLOC;
                if (strcmp(segname, "__TEXT") == 0 &&
                    ((flags & (MACHO_S_ATTR_PURE_INSTS | MACHO_S_ATTR_SOME_INSTS)) != 0u ||
                     strcmp(sectname, "__text") == 0)) {
                    fl |= LD_SEC_EXEC;
                }
                if (strcmp(segname, "__DATA") == 0 || strcmp(segname, "__DATA_CONST") == 0) {
                    fl |= LD_SEC_WRITE;
                }
                if (stype == MACHO_S_ZEROFILL || stype == MACHO_S_THREAD_LOCAL_ZEROFILL) {
                    fl |= LD_SEC_NOBITS;
                }
                if (stype == MACHO_S_THREAD_LOCAL_REGULAR || stype == MACHO_S_THREAD_LOCAL_ZEROFILL) {
                    fl |= LD_SEC_TLS;
                }
                if (stype == MACHO_S_THREAD_LOCAL_VARIABLES) fl |= LD_SEC_TLV_VARS;
                if (stype == MACHO_S_MOD_INIT_FUNC_PTRS)     fl |= LD_SEC_INIT_ARRAY;
                if (stype == MACHO_S_MOD_TERM_FUNC_PTRS)     fl |= LD_SEC_FINI_ARRAY;
                if (stype == MACHO_S_CSTRING_LITERALS)       fl |= LD_SEC_CSTRING;
                if ((flags & MACHO_S_ATTR_DEBUG) != 0u || strcmp(segname, "__DWARF") == 0 ||
                    strcmp(sectname, "__compact_unwind") == 0 || strcmp(sectname, "__eh_frame") == 0) {
                    fl |= LD_SEC_DISCARD;
                }
                s->flags = fl;

                if ((fl & LD_SEC_NOBITS) == 0u && size > 0u) {
                    if (!pir_range_ok(len, (uint64_t)offset, size)) {
                        pir_ld_error(ctx, "'%s': section %s,%s exceeds file size", obj->path, segname, sectname);
                        return false;
                    }
                    s->data = raw + offset;
                }

                /* Parse Mach-O relocations (8 bytes each, stored in reverse or forward order;
                 * ARM64 ADDEND precedes its target reloc, SUBTRACTOR precedes UNSIGNED!) */
                if (nreloc > 0u) {
                    uint64_t rel_bytes = 0u;
                    if (!pir_mul_u64_ok((uint64_t)nreloc, 8u, &rel_bytes) ||
                        !pir_range_ok(len, (uint64_t)reloff, rel_bytes)) {
                        pir_ld_error(ctx, "'%s': relocations for %s,%s exceed file size",
                                     obj->path, segname, sectname);
                        return false;
                    }
                    for (uint32_t ri = 0u; ri < nreloc; ++ri) {
                        const uint8_t *re = raw + reloff + (size_t)ri * 8u;
                        uint32_t r_addr = pir_buf_read_u32(re + 0u, false);
                        uint32_t word1  = pir_buf_read_u32(re + 4u, false);
                        PirLdReloc r;
                        memset(&r, 0, sizeof(r));
                        r.offset      = (uint64_t)r_addr;
                        r.sym_idx     = word1 & 0x00FFFFFFu;
                        r.sub_sym_idx = UINT32_MAX;
                        r.pcrel       = (uint8_t)((word1 >> 24u) & 1u);
                        r.length      = (uint8_t)((word1 >> 25u) & 3u);
                        r.is_extern   = (uint8_t)((word1 >> 27u) & 1u);
                        r.type        = (word1 >> 28u) & 0xFu;
                        pir_ld_insec_add_reloc(s, &r);
                    }
                }
            }
        } else if (cmd == MACHO_LC_SYMTAB && sz >= 24u) {
            symoff  = pir_buf_read_u32(raw + pos + 8u, false);
            nsyms   = pir_buf_read_u32(raw + pos + 12u, false);
            stroff  = pir_buf_read_u32(raw + pos + 16u, false);
            strsize = pir_buf_read_u32(raw + pos + 20u, false);
        }
        pos += sz;
    }

    if (nsyms > 0u) {
        uint64_t sym_bytes = 0u;
        if (!pir_mul_u64_ok((uint64_t)nsyms, 16u, &sym_bytes) ||
            !pir_range_ok(len, (uint64_t)symoff, sym_bytes) ||
            !pir_range_ok(len, (uint64_t)stroff, (uint64_t)strsize)) {
            pir_ld_error(ctx, "'%s': Mach-O symtab/strtab out of bounds", obj->path);
            return false;
        }
        obj->sym_len = nsyms;
        obj->syms    = (PirLdInSym *)calloc(nsyms, sizeof(PirLdInSym));
        if (!obj->syms) abort();

        for (uint32_t k = 0u; k < nsyms; ++k) {
            const uint8_t *nl = raw + symoff + (size_t)k * 16u;
            uint32_t n_strx  = pir_buf_read_u32(nl + 0u, false);
            uint8_t  n_type  = nl[4];
            uint8_t  n_sect  = nl[5];
            uint16_t n_desc  = pir_buf_read_u16(nl + 6u, false);
            uint64_t n_value = pir_buf_read_u64(nl + 8u, false);

            PirLdInSym *sy = &obj->syms[k];
            sy->name          = pir_strtab_dup(raw + stroff, (size_t)strsize, (size_t)n_strx);
            sy->sec_idx       = UINT32_MAX;
            sy->alias_sym_idx = UINT32_MAX;
            sy->global_idx    = UINT32_MAX;

            if ((n_type & MACHO_N_STAB) != 0u) {
                sy->bind = LD_BIND_LOCAL;
                sy->kind = LD_SYM_UNDEF;
                continue;
            }
            uint8_t ntype = n_type & MACHO_N_TYPE;
            bool is_ext   = (n_type & MACHO_N_EXT) != 0u;
            bool is_weak  = ((n_desc & MACHO_N_WEAK_DEF) != 0u) || ((n_desc & MACHO_N_WEAK_REF) != 0u);
            sy->bind      = !is_ext ? LD_BIND_LOCAL : (is_weak ? LD_BIND_WEAK : LD_BIND_GLOBAL);
            sy->is_hidden = (n_type & MACHO_N_PEXT) != 0u;

            if (ntype == MACHO_N_SECT && n_sect >= 1u && n_sect <= obj->sec_len) {
                uint32_t sidx = (uint32_t)(n_sect - 1u);
                sy->kind    = LD_SYM_DEF;
                sy->sec_idx = sidx;
                sy->value   = n_value - obj->secs[sidx].src_vmaddr;
                sy->is_func = (obj->secs[sidx].flags & LD_SEC_EXEC) != 0u;
                sy->is_tls  = (obj->secs[sidx].flags & (LD_SEC_TLS | LD_SEC_TLV_VARS)) != 0u;
            } else if (ntype == MACHO_N_ABS) {
                sy->kind  = LD_SYM_ABS;
                sy->value = n_value;
            } else if (ntype == MACHO_N_UNDF && is_ext && n_value > 0u) {
                /* Tentative common definition */
                sy->kind  = LD_SYM_COMMON;
                sy->size  = n_value;
                uint32_t p2 = (n_desc >> 8u) & 0xFu;
                sy->value = p2 ? (UINT64_C(1) << p2) : 8u;
            } else {
                sy->kind = LD_SYM_UNDEF;
            }
        }
    }
    return true;
}

/* =========================================================================
 * Mach-O 64-bit Executable Linker (MH_EXECUTE + Chained Fixups + Codesign)
 * ========================================================================= */

typedef struct {
    uint64_t vaddr;
    uint64_t target_va;   /* for rebase */
    uint32_t imp_ord;     /* for bind */
    int64_t  addend;
    bool     is_bind;
} MachoFixup;

typedef struct {
    char    *name;
    uint8_t  lib_ordinal; /* 1-based LC_LOAD_DYLIB ordinal */
    bool     weak_import;
    int64_t  addend;
} MachoImport;

static uint32_t macho_add_import(MachoImport **arr, uint32_t *len, uint32_t *cap,
                                 const char *name, uint8_t lib_ord, bool weak, int64_t addend) {
    for (uint32_t i = 0u; i < *len; ++i) {
        if ((*arr)[i].lib_ordinal == lib_ord && (*arr)[i].addend == addend &&
            strcmp((*arr)[i].name, name) == 0) {
            return i;
        }
    }
    if (*len == *cap) {
        uint32_t nc = *cap ? *cap * 2u : 32u;
        *arr = (MachoImport *)realloc(*arr, (size_t)nc * sizeof(MachoImport));
        if (!*arr) abort();
        *cap = nc;
    }
    uint32_t idx = (*len)++;
    (*arr)[idx].name        = pir_ld_strdup(name);
    (*arr)[idx].lib_ordinal = lib_ord;
    (*arr)[idx].weak_import = weak;
    (*arr)[idx].addend      = addend;
    return idx;
}

static void macho_add_fixup(MachoFixup **arr, uint32_t *len, uint32_t *cap, const MachoFixup *f) {
    if (*len == *cap) {
        uint32_t nc = *cap ? *cap * 2u : 64u;
        *arr = (MachoFixup *)realloc(*arr, (size_t)nc * sizeof(MachoFixup));
        if (!*arr) abort();
        *cap = nc;
    }
    (*arr)[(*len)++] = *f;
}

static int cmp_fixup_vaddr(const void *a, const void *b) {
    uint64_t va = ((const MachoFixup *)a)->vaddr;
    uint64_t vb = ((const MachoFixup *)b)->vaddr;
    return (va < vb) ? -1 : (va > vb) ? 1 : 0;
}

typedef struct {
    uint32_t obj_idx;
    uint32_t sym_idx;
    uint32_t global_idx; /* UINT32_MAX for local symbols */
    bool     is_tlv;
    bool     need_stub;
    uint32_t got_slot;
    uint32_t stub_slot;
    uint32_t tlv_slot;
} MachoGotReq;

static uint32_t macho_req_got(MachoGotReq **reqs, uint32_t *len, uint32_t *cap,
                              uint32_t obj_idx, uint32_t sym_idx, uint32_t gi,
                              bool is_tlv, bool need_stub) {
    for (uint32_t i = 0u; i < *len; ++i) {
        const MachoGotReq *r = &(*reqs)[i];
        if (r->is_tlv != is_tlv) continue;
        bool match = (gi != UINT32_MAX)
                     ? (r->global_idx == gi)
                     : (r->global_idx == UINT32_MAX && r->obj_idx == obj_idx && r->sym_idx == sym_idx);
        if (match) {
            if (need_stub) (*reqs)[i].need_stub = true;
            return i;
        }
    }
    if (*len == *cap) {
        uint32_t nc = *cap ? *cap * 2u : 32u;
        *reqs = (MachoGotReq *)realloc(*reqs, (size_t)nc * sizeof(MachoGotReq));
        if (!*reqs) abort();
        *cap = nc;
    }
    uint32_t idx = (*len)++;
    (*reqs)[idx].obj_idx    = obj_idx;
    (*reqs)[idx].sym_idx    = sym_idx;
    (*reqs)[idx].global_idx = gi;
    (*reqs)[idx].is_tlv     = is_tlv;
    (*reqs)[idx].need_stub  = need_stub;
    (*reqs)[idx].got_slot   = UINT32_MAX;
    (*reqs)[idx].stub_slot  = UINT32_MAX;
    (*reqs)[idx].tlv_slot   = UINT32_MAX;
    return idx;
}

static uint32_t macho_find_got_slot(const MachoGotReq *reqs, uint32_t len,
                                    uint32_t obj_idx, uint32_t sym_idx,
                                    uint32_t gi, bool is_tlv) {
    for (uint32_t i = 0u; i < len; ++i) {
        const MachoGotReq *r = &reqs[i];
        if (r->is_tlv != is_tlv) continue;
        bool match = (gi != UINT32_MAX)
                     ? (r->global_idx == gi)
                     : (r->global_idx == UINT32_MAX && r->obj_idx == obj_idx && r->sym_idx == sym_idx);
        if (match) return is_tlv ? r->tlv_slot : r->got_slot;
    }
    return UINT32_MAX;
}

static bool macho_insec_needs_fixup(const PirLdInSec *s, bool is_arm64) {
    bool has_sub = false;
    uint32_t uns_type = is_arm64 ? ARM64_RELOC_UNSIGNED : X86_64_RELOC_UNSIGNED;
    for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
        const PirLdReloc *r = &s->relocs[ri];
        if (is_arm64 && r->type == ARM64_RELOC_ADDEND) continue;
        if ((is_arm64 && r->type == ARM64_RELOC_SUBTRACTOR) ||
            (!is_arm64 && r->type == X86_64_RELOC_SUBTRACTOR)) {
            has_sub = true;
            continue;
        }
        if (has_sub) {
            has_sub = false;
            continue;
        }
        if (r->type == uns_type && r->length == 3u) return true;
    }
    return false;
}

static bool macho_target_is_tls(const PirLdCtx *ctx, const PirLdObj *o, const PirLdReloc *r) {
    if (!r->is_extern) {
        return r->sym_idx >= 1u && r->sym_idx <= o->sec_len &&
               (o->secs[r->sym_idx - 1u].flags & LD_SEC_TLS) != 0u;
    }
    if (r->sym_idx >= o->sym_len) return false;
    const PirLdInSym *sy = &o->syms[r->sym_idx];
    if (sy->bind == LD_BIND_LOCAL) {
        return sy->sec_idx < o->sec_len && (o->secs[sy->sec_idx].flags & LD_SEC_TLS) != 0u;
    }
    if (sy->global_idx < ctx->global_len) {
        const PirLdGlobal *g = &ctx->globals[sy->global_idx];
        return g->state == LD_G_DEFINED && g->obj_idx < ctx->obj_len &&
               g->sec_idx < ctx->objs[g->obj_idx].sec_len &&
               (ctx->objs[g->obj_idx].secs[g->sec_idx].flags & LD_SEC_TLS) != 0u;
    }
    return false;
}

static uint32_t macho_get_or_add_outsec(PirLdCtx *ctx, const char *seg, const char *sec,
                                        uint32_t flags, uint32_t fmt_type, uint64_t fmt_flags) {
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        if (ctx->out_secs[i].seg_name && strcmp(ctx->out_secs[i].seg_name, seg) == 0 &&
            strcmp(ctx->out_secs[i].name, sec) == 0) {
            return i;
        }
    }
    uint32_t idx = pir_ld_add_out_sec(ctx, sec, seg, flags);
    ctx->out_secs[idx].fmt_type  = fmt_type;
    ctx->out_secs[idx].fmt_flags = fmt_flags;
    return idx;
}

static bool macho_resolve_sym(PirLdCtx *ctx, const PirLdObj *o, const PirLdReloc *r,
                              uint32_t sym_idx, bool is_extern,
                              uint64_t *out_va, bool *out_is_dylib, uint32_t *out_gi, bool *ok) {
    *out_is_dylib = false;
    *out_gi       = UINT32_MAX;
    if (!is_extern) {
        /* Section-relative relocation: sym_idx is 1-based n_sect */
        if (sym_idx >= 1u && sym_idx <= o->sec_len && o->secs[sym_idx - 1u].out_sec >= 0) {
            *out_va = o->secs[sym_idx - 1u].vaddr;
            return true;
        }
        pir_ld_error(ctx, "'%s': invalid local section reloc target %u", o->path, sym_idx);
        *ok = false;
        return false;
    }
    if (sym_idx >= o->sym_len) {
        pir_ld_error(ctx, "'%s': reloc symbol index %u out of range", o->path, sym_idx);
        *ok = false;
        return false;
    }
    const PirLdInSym *sy = &o->syms[sym_idx];
    if (sy->bind == LD_BIND_LOCAL) {
        if (sy->kind == LD_SYM_ABS) { *out_va = sy->value; return true; }
        if (sy->sec_idx < o->sec_len && o->secs[sy->sec_idx].out_sec >= 0) {
            *out_va = o->secs[sy->sec_idx].vaddr + sy->value;
            return true;
        }
        pir_ld_error(ctx, "'%s': local symbol '%s' in discarded section", o->path, sy->name);
        *ok = false;
        return false;
    }
    uint32_t gi = sy->global_idx;
    if (gi < ctx->global_len) {
        const PirLdGlobal *g = &ctx->globals[gi];
        *out_gi = gi;
        if (g->state == LD_G_DEFINED || g->state == LD_G_COMMON ||
            g->state == LD_G_ABS || g->state == LD_G_LINKER) {
            *out_va = g->value;
            return true;
        }
        if (g->state == LD_G_DYLIB) {
            *out_is_dylib = true;
            *out_va       = 0u;
            return true;
        }
        if (sy->bind == LD_BIND_WEAK || ctx->allow_undef) {
            *out_va = 0u;
            return true;
        }
    }
    (void)r;
    pir_ld_error(ctx, "undefined symbol '%s' referenced from '%s'", sy->name, o->path);
    *ok = false;
    return false;
}

static void emit_macho_seg_cmd(PirByteBuf *out, const char *segname,
                               uint64_t vmaddr, uint64_t vmsize,
                               uint64_t fileoff, uint64_t filesize,
                               uint32_t maxprot, uint32_t initprot,
                               uint32_t nsects, uint32_t flags) {
    pir_bb_u32_le(out, MACHO_LC_SEGMENT_64);
    pir_bb_u32_le(out, 72u + 80u * nsects);
    pir_bb_fixed16(out, segname);
    pir_bb_u64_le(out, vmaddr);
    pir_bb_u64_le(out, vmsize);
    pir_bb_u64_le(out, fileoff);
    pir_bb_u64_le(out, filesize);
    pir_bb_u32_le(out, maxprot);
    pir_bb_u32_le(out, initprot);
    pir_bb_u32_le(out, nsects);
    pir_bb_u32_le(out, flags);
}

static void emit_macho_sec_hdr(PirByteBuf *out, const PirLdOutSec *os,
                               uint32_t reserved1, uint32_t reserved2) {
    pir_bb_fixed16(out, os->name);
    pir_bb_fixed16(out, os->seg_name);
    pir_bb_u64_le(out, os->vaddr);
    pir_bb_u64_le(out, os->len);
    pir_bb_u32_le(out, os->is_noload ? 0u : (uint32_t)os->file_off);
    pir_bb_u32_le(out, pir_log2_align_u32(os->align > 0u ? (uint32_t)os->align : 1u));
    pir_bb_u32_le(out, 0u); /* reloff */
    pir_bb_u32_le(out, 0u); /* nreloc */
    pir_bb_u32_le(out, (uint32_t)os->fmt_flags);
    pir_bb_u32_le(out, reserved1);
    pir_bb_u32_le(out, reserved2);
    pir_bb_u32_le(out, 0u); /* reserved3 */
}

static const char *path_basename(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? (s + 1) : p;
}

bool pir_ld_macho_link(PirLdCtx *ctx) {
    pir_ld_gc_sections(ctx);

    bool is_arm64 = (ctx->macho_cputype == MACHO_CPU_TYPE_ARM64);
    uint64_t page_sz = is_arm64 ? UINT64_C(0x4000) : UINT64_C(0x1000);
    uint64_t text_base = UINT64_C(0x100000000);

    /* Ensure /usr/lib/libSystem.B.dylib is always ordinal 1 */
    uint32_t sys_didx = pir_ld_add_dylib(ctx, "/usr/lib/libSystem.B.dylib", 0x054F0000u, 0x00010000u);
    ctx->dylibs[sys_didx].used = true;

    /* Provide __mh_execute_header */
    pir_ld_define_linker_sym(ctx, "__mh_execute_header", text_base, true);

    /* 1. Pre-scan relocations to collect GOT, stub, and TLV pointer requirements */
    MachoGotReq *reqs = NULL;
    uint32_t req_len = 0u, req_cap = 0u;
    bool has_tlv = false;

    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        const PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            const PirLdInSec *s = &o->secs[si];
            if (s->flags & LD_SEC_DISCARD) continue;
            if (s->flags & LD_SEC_TLV_VARS) has_tlv = true;
            for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
                const PirLdReloc *r = &s->relocs[ri];
                if (!r->is_extern || r->sym_idx >= o->sym_len) continue;
                const PirLdInSym *sy = &o->syms[r->sym_idx];
                const PirLdGlobal *g = (sy->global_idx != UINT32_MAX) ? &ctx->globals[sy->global_idx] : NULL;

                if (is_arm64) {
                    if (r->type == ARM64_RELOC_GOT_LOAD_PAGE21 || r->type == ARM64_RELOC_GOT_LOAD_PAGEOFF12 ||
                        r->type == ARM64_RELOC_POINTER_TO_GOT) {
                        (void)macho_req_got(&reqs, &req_len, &req_cap, oi, r->sym_idx, sy->global_idx, false, false);
                    } else if (r->type == ARM64_RELOC_TLVP_LOAD_PAGE21 || r->type == ARM64_RELOC_TLVP_LOAD_PAGEOFF12) {
                        has_tlv = true;
                        if (g) {
                            (void)macho_req_got(&reqs, &req_len, &req_cap, oi, r->sym_idx, sy->global_idx, true, false);
                        }
                    } else if (r->type == ARM64_RELOC_BRANCH26 && g && g->state == LD_G_DYLIB) {
                        (void)macho_req_got(&reqs, &req_len, &req_cap, oi, r->sym_idx, sy->global_idx, false, true);
                    }
                } else {
                    if (r->type == X86_64_RELOC_GOT_LOAD || r->type == X86_64_RELOC_GOT) {
                        (void)macho_req_got(&reqs, &req_len, &req_cap, oi, r->sym_idx, sy->global_idx, false, false);
                    } else if (r->type == X86_64_RELOC_TLV) {
                        has_tlv = true;
                        if (g) {
                            (void)macho_req_got(&reqs, &req_len, &req_cap, oi, r->sym_idx, sy->global_idx, true, false);
                        }
                    } else if (r->type == X86_64_RELOC_BRANCH && g && g->state == LD_G_DYLIB) {
                        (void)macho_req_got(&reqs, &req_len, &req_cap, oi, r->sym_idx, sy->global_idx, false, true);
                    }
                }
            }
        }
    }

    uint32_t n_got = 0u, n_stubs = 0u, n_tlv_ptrs = 0u;
    for (uint32_t i = 0u; i < req_len; ++i) {
        if (reqs[i].is_tlv) {
            reqs[i].tlv_slot = n_tlv_ptrs++;
            if (reqs[i].global_idx != UINT32_MAX) {
                ctx->globals[reqs[i].global_idx].tlv_slot = reqs[i].tlv_slot;
            }
        } else {
            reqs[i].got_slot = n_got++;
            if (reqs[i].global_idx != UINT32_MAX) {
                ctx->globals[reqs[i].global_idx].got_slot = reqs[i].got_slot;
            }
            if (reqs[i].need_stub) {
                reqs[i].stub_slot = n_stubs++;
                if (reqs[i].global_idx != UINT32_MAX) {
                    ctx->globals[reqs[i].global_idx].stub_slot = reqs[i].stub_slot;
                }
            }
        }
    }

    /* 2. Create & populate output sections grouped by segment (__TEXT, __DATA_CONST, __DATA) */
    /* Always create __TEXT,__text first */
    (void)macho_get_or_add_outsec(ctx, "__TEXT", "__text", LD_SEC_ALLOC | LD_SEC_EXEC,
                                  MACHO_S_REGULAR,
                                  MACHO_S_REGULAR | MACHO_S_ATTR_PURE_INSTS | MACHO_S_ATTR_SOME_INSTS);
    int32_t o_stubs = -1, o_got = -1, o_tlv_ptrs = -1;
    if (n_stubs > 0u) {
        uint32_t stub_sz = is_arm64 ? 12u : 6u;
        o_stubs = (int32_t)macho_get_or_add_outsec(
            ctx, "__TEXT", "__stubs", LD_SEC_ALLOC | LD_SEC_EXEC,
            MACHO_S_SYMBOL_STUBS,
            MACHO_S_SYMBOL_STUBS | MACHO_S_ATTR_PURE_INSTS | MACHO_S_ATTR_SOME_INSTS);
        (void)pir_ld_osec_append(&ctx->out_secs[o_stubs], NULL, (uint64_t)n_stubs * stub_sz,
                                 is_arm64 ? 4u : 1u, false);
    }

    /* Merge all input sections into output sections by (seg_name, sec_name) */
    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            PirLdInSec *s = &o->secs[si];
            if (s->flags & LD_SEC_DISCARD) continue;
            const char *seg = (s->seg_name && s->seg_name[0]) ? s->seg_name : "__DATA";
            uint32_t oflags = s->flags;
            /* Normalize __DATA_CONST for __mod_init_func / __mod_term_func */
            if (s->fmt_type == MACHO_S_MOD_INIT_FUNC_PTRS || s->fmt_type == MACHO_S_MOD_TERM_FUNC_PTRS) {
                seg = "__DATA_CONST";
                oflags |= LD_SEC_WRITE;
            } else if (strcmp(seg, "__TEXT") == 0 && (s->flags & LD_SEC_EXEC) == 0u &&
                       macho_insec_needs_fixup(s, is_arm64)) {
                /* Non-exec __TEXT section with 64-bit pointer relocs (e.g. __TEXT,__const vtables)
                 * must live in __DATA_CONST so dyld chained fixups can rebase/bind it. */
                seg = "__DATA_CONST";
                oflags |= LD_SEC_WRITE;
            }
            uint32_t idx = macho_get_or_add_outsec(ctx, seg, s->name, oflags, s->fmt_type, s->fmt_flags);
            PirLdOutSec *os = &ctx->out_secs[idx];
            bool nobits = (s->flags & LD_SEC_NOBITS) != 0u;
            uint64_t off = pir_ld_osec_append(os, nobits ? NULL : s->data, s->size, s->align, nobits);
            s->out_sec = (int32_t)idx;
            s->out_off = off;
        }
    }

    /* Place COMMON symbols into __DATA,__common (zerofill) */
    int32_t o_common = -1;
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        PirLdGlobal *g = &ctx->globals[i];
        if (g->state != LD_G_COMMON) continue;
        if (o_common < 0) {
            o_common = (int32_t)macho_get_or_add_outsec(
                ctx, "__DATA", "__common", LD_SEC_ALLOC | LD_SEC_WRITE | LD_SEC_NOBITS,
                MACHO_S_ZEROFILL, MACHO_S_ZEROFILL);
        }
        g->out_sec = o_common;
        g->out_off = pir_ld_osec_append(&ctx->out_secs[o_common], NULL,
                                        g->common_size, g->common_align, true);
    }

    if (n_got > 0u) {
        o_got = (int32_t)macho_get_or_add_outsec(
            ctx, "__DATA_CONST", "__got", LD_SEC_ALLOC | LD_SEC_WRITE,
            MACHO_S_NON_LAZY_SYMBOL_PTRS, MACHO_S_NON_LAZY_SYMBOL_PTRS);
        (void)pir_ld_osec_append(&ctx->out_secs[o_got], NULL, (uint64_t)n_got * 8u, 8u, false);
    }
    if (n_tlv_ptrs > 0u) {
        o_tlv_ptrs = (int32_t)macho_get_or_add_outsec(
            ctx, "__DATA", "__thread_ptrs", LD_SEC_ALLOC | LD_SEC_WRITE,
            MACHO_S_THREAD_LOCAL_VAR_PTRS, MACHO_S_THREAD_LOCAL_VAR_PTRS);
        (void)pir_ld_osec_append(&ctx->out_secs[o_tlv_ptrs], NULL, (uint64_t)n_tlv_ptrs * 8u, 8u, false);
    }

    /* 3. Group output sections into segments (dynamically sized, TLV strictly adjacent):
     *    seg 0: __PAGEZERO
     *    seg 1: __TEXT
     *    seg 2: __DATA_CONST (if non-empty)
     *    seg 3: __DATA       (if non-empty: non-zerofill, __thread_data, __thread_bss, other zerofill)
     *    seg last: __LINKEDIT
     */
    size_t max_secs = ctx->out_sec_len ? (size_t)ctx->out_sec_len : 1u;
    uint32_t *text_secs   = (uint32_t *)malloc(max_secs * sizeof(uint32_t));
    uint32_t *dconst_secs = (uint32_t *)malloc(max_secs * sizeof(uint32_t));
    uint32_t *data_secs   = (uint32_t *)malloc(max_secs * sizeof(uint32_t));
    uint32_t *osec_nsect  = (uint32_t *)calloc(max_secs, sizeof(uint32_t));
    if (!text_secs || !dconst_secs || !data_secs || !osec_nsect) abort();
    uint32_t n_text = 0u, n_dconst = 0u, n_data = 0u;

    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        PirLdOutSec *os = &ctx->out_secs[i];
        if (strcmp(os->seg_name, "__TEXT") == 0) {
            text_secs[n_text++] = i;
        } else if (strcmp(os->seg_name, "__DATA_CONST") == 0) {
            dconst_secs[n_dconst++] = i;
        } else {
            /* Fold custom segment names into __DATA so section headers match parent segment */
            if (strcmp(os->seg_name, "__DATA") != 0) {
                free(os->seg_name);
                os->seg_name = pir_ld_strdup("__DATA");
            }
            if (!os->is_noload && os->fmt_type != MACHO_S_THREAD_LOCAL_REGULAR) {
                data_secs[n_data++] = i;
            }
        }
    }
    /* __thread_data MUST be the last non-zerofill section in __DATA */
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        const PirLdOutSec *os = &ctx->out_secs[i];
        if (strcmp(os->seg_name, "__DATA") == 0 && !os->is_noload &&
            os->fmt_type == MACHO_S_THREAD_LOCAL_REGULAR) {
            data_secs[n_data++] = i;
        }
    }
    /* __thread_bss MUST be the first zerofill section in __DATA (strictly adjacent to __thread_data) */
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        const PirLdOutSec *os = &ctx->out_secs[i];
        if (strcmp(os->seg_name, "__DATA") == 0 && os->is_noload &&
            os->fmt_type == MACHO_S_THREAD_LOCAL_ZEROFILL) {
            data_secs[n_data++] = i;
        }
    }
    /* Remaining zerofill sections (__bss, __common, ...) */
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        const PirLdOutSec *os = &ctx->out_secs[i];
        if (strcmp(os->seg_name, "__DATA") == 0 && os->is_noload &&
            os->fmt_type != MACHO_S_THREAD_LOCAL_ZEROFILL) {
            data_secs[n_data++] = i;
        }
    }

    /* Record 1-based Mach-O n_sect ordinals for LC_SYMTAB */
    uint32_t cur_nsect = 1u;
    for (uint32_t i = 0u; i < n_text; ++i)   osec_nsect[text_secs[i]]   = cur_nsect++;
    for (uint32_t i = 0u; i < n_dconst; ++i) osec_nsect[dconst_secs[i]] = cur_nsect++;
    for (uint32_t i = 0u; i < n_data; ++i)   osec_nsect[data_secs[i]]   = cur_nsect++;

    /* Count used dylibs and assign 1-based ordinals */
    uint8_t *dylib_ord = (uint8_t *)calloc(ctx->dylib_len + 1u, 1u);
    if (!dylib_ord) abort();
    uint32_t n_used_dylibs = 0u;
    /* Ensure libSystem.B.dylib is ordinal 1 */
    dylib_ord[sys_didx] = (uint8_t)(++n_used_dylibs);
    for (uint32_t i = 0u; i < ctx->dylib_len; ++i) {
        if (i != sys_didx && ctx->dylibs[i].used) {
            dylib_ord[i] = (uint8_t)(++n_used_dylibs);
        }
    }

    /* Compute exact header + load command size so __TEXT sections start right after commands */
    uint32_t lc_dylinker_sz = (uint32_t)pir_align_up_u64(12u + strlen("/usr/lib/dyld") + 1u, 8u);
    uint32_t dylib_cmds_sz  = 0u;
    for (uint32_t i = 0u; i < ctx->dylib_len; ++i) {
        if (dylib_ord[i] == 0u) continue;
        dylib_cmds_sz += (uint32_t)pir_align_up_u64(24u + strlen(ctx->dylibs[i].install_name) + 1u, 8u);
    }

    bool has_dconst = (n_dconst > 0u);
    bool has_data   = (n_data > 0u);
    uint32_t nsegs  = 3u + (has_dconst ? 1u : 0u) + (has_data ? 1u : 0u); /* PAGEZERO, TEXT, [DC], [D], LINKEDIT */

    uint32_t sizeofcmds =
        72u +                                  /* __PAGEZERO */
        (72u + 80u * n_text) +                 /* __TEXT */
        (has_dconst ? (72u + 80u * n_dconst) : 0u) +
        (has_data   ? (72u + 80u * n_data)   : 0u) +
        72u +                                  /* __LINKEDIT */
        16u +                                  /* LC_DYLD_CHAINED_FIXUPS */
        16u +                                  /* LC_DYLD_EXPORTS_TRIE */
        24u +                                  /* LC_SYMTAB */
        80u +                                  /* LC_DYSYMTAB */
        lc_dylinker_sz +                       /* LC_LOAD_DYLINKER */
        24u +                                  /* LC_UUID */
        24u +                                  /* LC_BUILD_VERSION */
        16u +                                  /* LC_SOURCE_VERSION */
        24u +                                  /* LC_MAIN */
        dylib_cmds_sz +                        /* LC_LOAD_DYLIB * N */
        16u;                                   /* LC_CODE_SIGNATURE */
    uint32_t ncmds = nsegs + 10u + n_used_dylibs;

    /* Layout __TEXT */
    uint64_t cur_off = pir_align_up_u64(32u + (uint64_t)sizeofcmds, 16u);
    for (uint32_t i = 0u; i < n_text; ++i) {
        PirLdOutSec *os = &ctx->out_secs[text_secs[i]];
        cur_off      = pir_align_up_u64(cur_off, os->align);
        os->file_off = cur_off;
        os->vaddr    = text_base + cur_off;
        cur_off     += os->len;
    }
    uint64_t text_filesz = pir_align_up_u64(cur_off, page_sz);
    uint64_t text_vmsz   = text_filesz;

    /* Layout __DATA_CONST */
    uint64_t dc_vmaddr = text_base + text_vmsz;
    uint64_t dc_fileoff = text_filesz;
    uint64_t dc_filesz = 0u, dc_vmsz = 0u;
    if (has_dconst) {
        uint64_t off = 0u;
        for (uint32_t i = 0u; i < n_dconst; ++i) {
            PirLdOutSec *os = &ctx->out_secs[dconst_secs[i]];
            off          = pir_align_up_u64(off, os->align);
            os->file_off = dc_fileoff + off;
            os->vaddr    = dc_vmaddr + off;
            off         += os->len;
        }
        dc_filesz = pir_align_up_u64(off, page_sz);
        dc_vmsz   = dc_filesz;
    }

    /* Layout __DATA */
    uint64_t d_vmaddr  = dc_vmaddr + dc_vmsz;
    uint64_t d_fileoff = dc_fileoff + dc_filesz;
    uint64_t d_filesz  = 0u, d_vmsz = 0u;
    if (has_data) {
        uint64_t off = 0u;
        uint64_t file_end = 0u;
        for (uint32_t i = 0u; i < n_data; ++i) {
            PirLdOutSec *os = &ctx->out_secs[data_secs[i]];
            off       = pir_align_up_u64(off, os->align);
            os->vaddr = d_vmaddr + off;
            if (!os->is_noload) {
                os->file_off = d_fileoff + off;
                file_end     = off + os->len;
            }
            off += os->len;
        }
        d_filesz = pir_align_up_u64(file_end, page_sz);
        d_vmsz   = pir_align_up_u64(off, page_sz);
    }

    uint64_t linkedit_vmaddr  = d_vmaddr + d_vmsz;
    uint64_t linkedit_fileoff = d_fileoff + d_filesz;

    /* 4. Update all input sections & global symbol addresses */
    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            PirLdInSec *s = &o->secs[si];
            if (s->out_sec >= 0) {
                s->vaddr = ctx->out_secs[s->out_sec].vaddr + s->out_off;
            }
        }
    }
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        PirLdGlobal *g = &ctx->globals[i];
        if (g->state == LD_G_DEFINED && g->obj_idx < ctx->obj_len) {
            const PirLdObj *o = &ctx->objs[g->obj_idx];
            if (g->sec_idx < o->sec_len && o->secs[g->sec_idx].out_sec >= 0) {
                g->value = o->secs[g->sec_idx].vaddr + o->syms[g->sym_idx].value;
            }
        } else if (g->state == LD_G_COMMON && g->out_sec >= 0) {
            g->value = ctx->out_secs[g->out_sec].vaddr + g->out_off;
        }
    }

    /* 5. Populate GOT, TLV ptrs, and __stubs, recording chained fixups */
    MachoImport *imports = NULL;
    uint32_t imp_len = 0u, imp_cap = 0u;
    MachoFixup *fixups = NULL;
    uint32_t fix_len = 0u, fix_cap = 0u;

    for (uint32_t i = 0u; i < req_len; ++i) {
        const MachoGotReq *rq = &reqs[i];
        uint64_t slot_va = rq->is_tlv
                           ? (ctx->out_secs[o_tlv_ptrs].vaddr + (uint64_t)rq->tlv_slot * 8u)
                           : (ctx->out_secs[o_got].vaddr + (uint64_t)rq->got_slot * 8u);
        MachoFixup fx;
        memset(&fx, 0, sizeof(fx));
        fx.vaddr = slot_va;
        bool emit_fx = false;
        if (rq->global_idx != UINT32_MAX) {
            const PirLdGlobal *g = &ctx->globals[rq->global_idx];
            if (g->state == LD_G_DYLIB) {
                uint8_t ord = (g->dylib_idx < ctx->dylib_len) ? dylib_ord[g->dylib_idx] : 1u;
                fx.is_bind = true;
                fx.imp_ord = macho_add_import(&imports, &imp_len, &imp_cap, g->name, ord, g->is_weak, 0);
                emit_fx = true;
            } else if (g->state != LD_G_UNDEF) {
                fx.is_bind   = false;
                fx.target_va = g->value;
                emit_fx = true;
            }
        } else if (rq->obj_idx < ctx->obj_len && rq->sym_idx < ctx->objs[rq->obj_idx].sym_len) {
            const PirLdObj *lo = &ctx->objs[rq->obj_idx];
            const PirLdInSym *lsy = &lo->syms[rq->sym_idx];
            if (lsy->kind == LD_SYM_ABS) {
                fx.is_bind   = false;
                fx.target_va = lsy->value;
                emit_fx = true;
            } else if (lsy->sec_idx < lo->sec_len && lo->secs[lsy->sec_idx].out_sec >= 0) {
                fx.is_bind   = false;
                fx.target_va = lo->secs[lsy->sec_idx].vaddr + lsy->value;
                emit_fx = true;
            }
        }
        if (emit_fx) {
            macho_add_fixup(&fixups, &fix_len, &fix_cap, &fx);
        }

        if (rq->need_stub && o_stubs >= 0) {
            uint64_t got_va = ctx->out_secs[o_got].vaddr + (uint64_t)rq->got_slot * 8u;
            if (is_arm64) {
                uint64_t stub_off = (uint64_t)rq->stub_slot * 12u;
                uint64_t stub_va  = ctx->out_secs[o_stubs].vaddr + stub_off;
                uint8_t *p = ctx->out_secs[o_stubs].buf + stub_off;
                int64_t pdelta = (int64_t)(got_va & ~UINT64_C(0xFFF)) - (int64_t)(stub_va & ~UINT64_C(0xFFF));
                uint32_t imm21 = (uint32_t)(pdelta >> 12) & 0x1FFFFFu;
                uint32_t adrp  = 0x90000010u | ((imm21 & 3u) << 29u) | (((imm21 >> 2u) & 0x7FFFFu) << 5u);
                uint32_t ldr   = 0xF9400210u | ((uint32_t)((got_va & 0xFFFu) >> 3u) << 10u);
                uint32_t br    = 0xD61F0200u;
                pir_buf_patch_u32(p + 0u, adrp, false);
                pir_buf_patch_u32(p + 4u, ldr,  false);
                pir_buf_patch_u32(p + 8u, br,   false);
            } else {
                uint64_t stub_off = (uint64_t)rq->stub_slot * 6u;
                uint64_t stub_va  = ctx->out_secs[o_stubs].vaddr + stub_off;
                uint8_t *p = ctx->out_secs[o_stubs].buf + stub_off;
                p[0] = 0xFFu; p[1] = 0x25u;
                pir_buf_patch_u32(p + 2u, (uint32_t)((int64_t)got_va - (int64_t)(stub_va + 6u)), false);
            }
        }
    }

    /* Compute Mach-O TLS backing start (__thread_data, or __thread_bss if no __thread_data) */
    uint64_t tls_backing_va = 0u;
    for (uint32_t i = 0u; i < n_data; ++i) {
        const PirLdOutSec *os = &ctx->out_secs[data_secs[i]];
        if (os->fmt_type == MACHO_S_THREAD_LOCAL_REGULAR) {
            tls_backing_va = os->vaddr;
            break;
        }
    }
    if (tls_backing_va == 0u) {
        for (uint32_t i = 0u; i < n_data; ++i) {
            const PirLdOutSec *os = &ctx->out_secs[data_secs[i]];
            if (os->fmt_type == MACHO_S_THREAD_LOCAL_ZEROFILL) {
                tls_backing_va = os->vaddr;
                break;
            }
        }
    }

    /* 6. Apply all Mach-O relocations (and record chained fixups for 64-bit data pointers) */
    bool ok = true;
    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        const PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            const PirLdInSec *ts = &o->secs[si];
            if (ts->out_sec < 0 || ts->reloc_len == 0u) continue;
            PirLdOutSec *os = &ctx->out_secs[ts->out_sec];
            if (os->is_noload || !os->buf) continue;

            int64_t pending_addend = 0;
            bool    has_pending_addend = false;
            bool    has_subtractor = false;
            uint64_t sub_va = 0u;

            for (uint32_t ri = 0u; ri < ts->reloc_len; ++ri) {
                const PirLdReloc *r = &ts->relocs[ri];
                if (is_arm64 && r->type == ARM64_RELOC_ADDEND) {
                    /* Signed 24-bit addend in r->sym_idx */
                    uint32_t u24 = r->sym_idx & 0xFFFFFFu;
                    pending_addend = (u24 & 0x800000u) ? (int64_t)(int32_t)(u24 | 0xFF000000u) : (int64_t)u24;
                    has_pending_addend = true;
                    continue;
                }
                if ((is_arm64 && r->type == ARM64_RELOC_SUBTRACTOR) ||
                    (!is_arm64 && r->type == X86_64_RELOC_SUBTRACTOR)) {
                    bool dummy_dy = false; uint32_t dummy_gi = UINT32_MAX;
                    (void)macho_resolve_sym(ctx, o, r, r->sym_idx, r->is_extern != 0u,
                                            &sub_va, &dummy_dy, &dummy_gi, &ok);
                    has_subtractor = true;
                    continue;
                }

                uint64_t rel_width = (r->length == 3u &&
                                      (has_subtractor ||
                                       (is_arm64 && r->type == ARM64_RELOC_UNSIGNED) ||
                                       (!is_arm64 && r->type == X86_64_RELOC_UNSIGNED))) ? 8u : 4u;
                if (!pir_ld_reloc_in_bounds(ctx, o, r->offset, rel_width, ts->size)) {
                    has_pending_addend = false;
                    has_subtractor = false;
                    ok = false;
                    continue;
                }

                uint64_t S = 0u;
                bool is_dylib = false;
                uint32_t gi = UINT32_MAX;
                (void)macho_resolve_sym(ctx, o, r, r->sym_idx, r->is_extern != 0u,
                                        &S, &is_dylib, &gi, &ok);

                uint64_t P = ts->vaddr + r->offset;
                uint8_t *loc = os->buf + ts->out_off + r->offset;
                int64_t add = has_pending_addend ? pending_addend : 0;
                has_pending_addend = false;

                if (has_subtractor) {
                    has_subtractor = false;
                    if (r->length == 3u) {
                        int64_t cur = (int64_t)pir_buf_read_u64(loc, false);
                        pir_buf_patch_u64(loc, (uint64_t)((int64_t)S - (int64_t)sub_va + cur), false);
                    } else {
                        int64_t cur = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                        pir_buf_patch_u32(loc, (uint32_t)((int64_t)S - (int64_t)sub_va + cur), false);
                    }
                    continue;
                }

                bool in_text_seg = (os->seg_name && strcmp(os->seg_name, "__TEXT") == 0);

                if (is_arm64) {
                    switch (r->type) {
                        case ARM64_RELOC_UNSIGNED:
                            if (r->length == 3u) {
                                int64_t in_add = (int64_t)pir_buf_read_u64(loc, false) + add;
                                if (!r->is_extern && r->sym_idx >= 1u && r->sym_idx <= o->sec_len) {
                                    in_add -= (int64_t)o->secs[r->sym_idx - 1u].src_vmaddr;
                                }
                                MachoFixup fx;
                                memset(&fx, 0, sizeof(fx));
                                fx.vaddr = P;
                                if (is_dylib && gi < ctx->global_len) {
                                    if (in_text_seg) {
                                        pir_ld_error(ctx, "'%s': 64-bit dylib bind in read-only __TEXT", o->path);
                                        ok = false;
                                        break;
                                    }
                                    const PirLdGlobal *g = &ctx->globals[gi];
                                    uint8_t ord = (g->dylib_idx < ctx->dylib_len) ? dylib_ord[g->dylib_idx] : 1u;
                                    fx.is_bind = true;
                                    fx.addend  = in_add;
                                    fx.imp_ord = macho_add_import(&imports, &imp_len, &imp_cap,
                                                                  g->name, ord, g->is_weak, in_add);
                                    macho_add_fixup(&fixups, &fix_len, &fix_cap, &fx);
                                } else if ((ts->flags & LD_SEC_TLV_VARS) != 0u && S != 0u &&
                                           macho_target_is_tls(ctx, o, r)) {
                                    /* __thread_vars[2] stores byte offset from start of __thread_data/__thread_bss */
                                    uint64_t tva = (uint64_t)((int64_t)S + in_add);
                                    pir_buf_patch_u64(loc, tva - tls_backing_va, false);
                                } else if (S != 0u) {
                                    uint64_t tva = (uint64_t)((int64_t)S + in_add);
                                    if (in_text_seg) {
                                        pir_buf_patch_u64(loc, tva, false);
                                    } else {
                                        fx.is_bind   = false;
                                        fx.target_va = tva;
                                        macho_add_fixup(&fixups, &fix_len, &fix_cap, &fx);
                                    }
                                } else {
                                    pir_buf_patch_u64(loc, 0u, false);
                                }
                            } else {
                                int64_t in_add = (int64_t)(int32_t)pir_buf_read_u32(loc, false) + add;
                                if (!r->is_extern && r->sym_idx >= 1u && r->sym_idx <= o->sec_len) {
                                    in_add -= (int64_t)o->secs[r->sym_idx - 1u].src_vmaddr;
                                }
                                pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + in_add), false);
                            }
                            break;
                        case ARM64_RELOC_BRANCH26: {
                            uint64_t target = S;
                            if (is_dylib && gi < ctx->global_len && ctx->globals[gi].stub_slot != UINT32_MAX) {
                                target = ctx->out_secs[o_stubs].vaddr + (uint64_t)ctx->globals[gi].stub_slot * 12u;
                            }
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            int64_t br_add = add;
                            if (!r->is_extern && r->sym_idx >= 1u && r->sym_idx <= o->sec_len) {
                                uint32_t raw26 = insn & 0x03FFFFFFu;
                                int64_t s26 = (raw26 & 0x02000000u)
                                              ? (int64_t)(int32_t)(raw26 | 0xFC000000u) : (int64_t)raw26;
                                uint64_t orig_t = (uint64_t)((int64_t)(ts->src_vmaddr + r->offset) + (s26 * 4));
                                br_add += (int64_t)(orig_t - o->secs[r->sym_idx - 1u].src_vmaddr);
                            }
                            int64_t diff_b = (int64_t)target + br_add - (int64_t)P;
                            if (!pir_ld_check_srange(ctx, o, diff_b, 28u, 3u)) { ok = false; break; }
                            int64_t diff = diff_b >> 2;
                            pir_buf_patch_u32(loc, (insn & 0xFC000000u) | ((uint32_t)diff & 0x03FFFFFFu), false);
                            break;
                        }
                        case ARM64_RELOC_PAGE21: {
                            uint64_t target = (uint64_t)((int64_t)S + add);
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            int64_t d = (int64_t)(target & ~UINT64_C(0xFFF)) - (int64_t)(P & ~UINT64_C(0xFFF));
                            if (!pir_ld_check_srange(ctx, o, d, 33u, 0xFFFu)) { ok = false; break; }
                            uint32_t imm21 = (uint32_t)(d >> 12) & 0x1FFFFFu;
                            insn = (insn & 0x9F00001Fu) | ((imm21 & 3u) << 29u) | (((imm21 >> 2u) & 0x7FFFFu) << 5u);
                            pir_buf_patch_u32(loc, insn, false);
                            break;
                        }
                        case ARM64_RELOC_PAGEOFF12: {
                            uint64_t target = (uint64_t)((int64_t)S + add);
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            unsigned shift = 0u;
                            /* Detect LDR/STR unsigned-offset (bit 24=1, bits 29..27 != 0b010 -> bits 31..30 = size) */
                            if ((insn & 0x3B000000u) == 0x39000000u) {
                                shift = (insn >> 30u) & 3u;
                                /* 128-bit SIMD LDR/STR q: bit 26=1 (V), bit 23=1 (opc[1]) */
                                if (((insn >> 26u) & 1u) != 0u && ((insn >> 23u) & 1u) != 0u && shift == 0u) {
                                    shift = 4u;
                                }
                            }
                            uint32_t imm12 = (uint32_t)((target & 0xFFFu) >> shift);
                            pir_buf_patch_u32(loc, (insn & ~(0xFFFu << 10u)) | (imm12 << 10u), false);
                            break;
                        }
                        case ARM64_RELOC_TLVP_LOAD_PAGE21: {
                            uint64_t target = S;
                            if (is_dylib && gi < ctx->global_len && ctx->globals[gi].tlv_slot != UINT32_MAX) {
                                target = ctx->out_secs[o_tlv_ptrs].vaddr + (uint64_t)ctx->globals[gi].tlv_slot * 8u;
                            }
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            int64_t d = (int64_t)(target & ~UINT64_C(0xFFF)) - (int64_t)(P & ~UINT64_C(0xFFF));
                            if (!pir_ld_check_srange(ctx, o, d, 33u, 0xFFFu)) { ok = false; break; }
                            uint32_t imm21 = (uint32_t)(d >> 12) & 0x1FFFFFu;
                            insn = (insn & 0x9F00001Fu) | ((imm21 & 3u) << 29u) | (((imm21 >> 2u) & 0x7FFFFu) << 5u);
                            pir_buf_patch_u32(loc, insn, false);
                            break;
                        }
                        case ARM64_RELOC_GOT_LOAD_PAGE21: {
                            uint32_t gslot = macho_find_got_slot(reqs, req_len, oi, r->sym_idx, gi, false);
                            uint64_t slot_va = (gslot != UINT32_MAX && o_got >= 0)
                                               ? (ctx->out_secs[o_got].vaddr + (uint64_t)gslot * 8u) : S;
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            int64_t d = (int64_t)(slot_va & ~UINT64_C(0xFFF)) - (int64_t)(P & ~UINT64_C(0xFFF));
                            if (!pir_ld_check_srange(ctx, o, d, 33u, 0xFFFu)) { ok = false; break; }
                            uint32_t imm21 = (uint32_t)(d >> 12) & 0x1FFFFFu;
                            insn = (insn & 0x9F00001Fu) | ((imm21 & 3u) << 29u) | (((imm21 >> 2u) & 0x7FFFFu) << 5u);
                            pir_buf_patch_u32(loc, insn, false);
                            break;
                        }
                        case ARM64_RELOC_TLVP_LOAD_PAGEOFF12: {
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            if (is_dylib && gi < ctx->global_len && ctx->globals[gi].tlv_slot != UINT32_MAX) {
                                uint64_t slot_va = ctx->out_secs[o_tlv_ptrs].vaddr + (uint64_t)ctx->globals[gi].tlv_slot * 8u;
                                uint32_t imm12 = (uint32_t)((slot_va & 0xFFFu) >> 3u);
                                pir_buf_patch_u32(loc, (insn & ~(0xFFFu << 10u)) | (imm12 << 10u), false);
                            } else {
                                /* Relax `ldr xD, [xN, #lo12]` -> `add xD, xN, #(S & 0xFFF)` for in-image TLV */
                                uint32_t add_ins = 0x91000000u | (insn & 0x3FFu) | (((uint32_t)S & 0xFFFu) << 10u);
                                pir_buf_patch_u32(loc, add_ins, false);
                            }
                            break;
                        }
                        case ARM64_RELOC_GOT_LOAD_PAGEOFF12: {
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            uint32_t gslot = macho_find_got_slot(reqs, req_len, oi, r->sym_idx, gi, false);
                            if (gslot != UINT32_MAX && o_got >= 0) {
                                uint64_t slot_va = ctx->out_secs[o_got].vaddr + (uint64_t)gslot * 8u;
                                uint32_t imm12 = (uint32_t)((slot_va & 0xFFFu) >> 3u);
                                pir_buf_patch_u32(loc, (insn & ~(0xFFFu << 10u)) | (imm12 << 10u), false);
                            } else {
                                uint32_t add_ins = 0x91000000u | (insn & 0x3FFu) | (((uint32_t)S & 0xFFFu) << 10u);
                                pir_buf_patch_u32(loc, add_ins, false);
                            }
                            break;
                        }
                        case ARM64_RELOC_POINTER_TO_GOT: {
                            uint32_t gslot = macho_find_got_slot(reqs, req_len, oi, r->sym_idx, gi, false);
                            uint64_t slot_va = (gslot != UINT32_MAX && o_got >= 0)
                                               ? (ctx->out_secs[o_got].vaddr + (uint64_t)gslot * 8u) : S;
                            int64_t diff = (int64_t)slot_va - (int64_t)P;
                            if (!pir_ld_check_srange(ctx, o, diff, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)diff, false);
                            break;
                        }
                        default:
                            pir_ld_error(ctx, "'%s': unsupported ARM64 Mach-O reloc %u", o->path, r->type);
                            ok = false;
                            break;
                    }
                } else {
                    /* x86-64 Mach-O */
                    switch (r->type) {
                        case X86_64_RELOC_UNSIGNED:
                            if (r->length == 3u) {
                                int64_t in_add = (int64_t)pir_buf_read_u64(loc, false);
                                if (!r->is_extern && r->sym_idx >= 1u && r->sym_idx <= o->sec_len) {
                                    in_add -= (int64_t)o->secs[r->sym_idx - 1u].src_vmaddr;
                                }
                                MachoFixup fx;
                                memset(&fx, 0, sizeof(fx));
                                fx.vaddr = P;
                                if (is_dylib && gi < ctx->global_len) {
                                    if (in_text_seg) {
                                        pir_ld_error(ctx, "'%s': 64-bit dylib bind in read-only __TEXT", o->path);
                                        ok = false;
                                        break;
                                    }
                                    const PirLdGlobal *g = &ctx->globals[gi];
                                    uint8_t ord = (g->dylib_idx < ctx->dylib_len) ? dylib_ord[g->dylib_idx] : 1u;
                                    fx.is_bind = true;
                                    fx.addend  = in_add;
                                    fx.imp_ord = macho_add_import(&imports, &imp_len, &imp_cap,
                                                                  g->name, ord, g->is_weak, in_add);
                                    macho_add_fixup(&fixups, &fix_len, &fix_cap, &fx);
                                } else if ((ts->flags & LD_SEC_TLV_VARS) != 0u && S != 0u &&
                                           macho_target_is_tls(ctx, o, r)) {
                                    /* __thread_vars[2] stores byte offset from start of __thread_data/__thread_bss */
                                    uint64_t tva = (uint64_t)((int64_t)S + in_add);
                                    pir_buf_patch_u64(loc, tva - tls_backing_va, false);
                                } else if (S != 0u) {
                                    uint64_t tva = (uint64_t)((int64_t)S + in_add);
                                    if (in_text_seg) {
                                        pir_buf_patch_u64(loc, tva, false);
                                    } else {
                                        fx.is_bind   = false;
                                        fx.target_va = tva;
                                        macho_add_fixup(&fixups, &fix_len, &fix_cap, &fx);
                                    }
                                } else {
                                    pir_buf_patch_u64(loc, 0u, false);
                                }
                            } else {
                                int64_t in_add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                                if (!r->is_extern && r->sym_idx >= 1u && r->sym_idx <= o->sec_len) {
                                    in_add -= (int64_t)o->secs[r->sym_idx - 1u].src_vmaddr;
                                }
                                pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + in_add), false);
                            }
                            break;
                        case X86_64_RELOC_BRANCH: {
                            int64_t in_add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                            if (!r->is_extern && r->sym_idx >= 1u && r->sym_idx <= o->sec_len) {
                                uint64_t orig_p = ts->src_vmaddr + r->offset + 4u;
                                uint64_t orig_t = (uint64_t)((int64_t)orig_p + in_add);
                                in_add = (int64_t)(orig_t - o->secs[r->sym_idx - 1u].src_vmaddr);
                            }
                            uint64_t target = S;
                            if (is_dylib && gi < ctx->global_len && ctx->globals[gi].stub_slot != UINT32_MAX) {
                                target = ctx->out_secs[o_stubs].vaddr + (uint64_t)ctx->globals[gi].stub_slot * 6u;
                            }
                            int64_t diff = (int64_t)target + in_add - (int64_t)(P + 4u);
                            if (!pir_ld_check_srange(ctx, o, diff, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)diff, false);
                            break;
                        }
                        case X86_64_RELOC_SIGNED:
                        case X86_64_RELOC_SIGNED_1:
                        case X86_64_RELOC_SIGNED_2:
                        case X86_64_RELOC_SIGNED_4: {
                            int64_t extra = (r->type == X86_64_RELOC_SIGNED_1) ? 1
                                          : (r->type == X86_64_RELOC_SIGNED_2) ? 2
                                          : (r->type == X86_64_RELOC_SIGNED_4) ? 4 : 0;
                            int64_t in_add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                            int64_t diff;
                            if (!r->is_extern && r->sym_idx >= 1u && r->sym_idx <= o->sec_len) {
                                /* Local Mach-O RIP-rel addend is relative to original P+4+extra */
                                uint64_t orig_p = ts->src_vmaddr + r->offset + 4u + (uint64_t)extra;
                                uint64_t orig_t = (uint64_t)((int64_t)orig_p + in_add);
                                int64_t sec_off = (int64_t)(orig_t - o->secs[r->sym_idx - 1u].src_vmaddr);
                                diff = (int64_t)S + sec_off - (int64_t)(P + 4u + (uint64_t)extra);
                            } else {
                                /* External Mach-O SIGNED_1/2/4 in-place addend already includes -extra. */
                                diff = (int64_t)S + in_add - (int64_t)(P + 4u);
                            }
                            if (!pir_ld_check_srange(ctx, o, diff, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)diff, false);
                            break;
                        }
                        case X86_64_RELOC_GOT_LOAD:
                        case X86_64_RELOC_GOT: {
                            int64_t in_add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                            uint32_t gslot = macho_find_got_slot(reqs, req_len, oi, r->sym_idx, gi, false);
                            uint64_t slot_va;
                            if (gslot != UINT32_MAX && o_got >= 0) {
                                slot_va = ctx->out_secs[o_got].vaddr + (uint64_t)gslot * 8u;
                            } else {
                                if (r->type == X86_64_RELOC_GOT_LOAD && r->offset >= 2u && loc[-2] == 0x8Bu) {
                                    loc[-2] = 0x8Du;
                                }
                                slot_va = S;
                            }
                            int64_t diff = (int64_t)slot_va + in_add - (int64_t)(P + 4u);
                            if (!pir_ld_check_srange(ctx, o, diff, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)diff, false);
                            break;
                        }
                        case X86_64_RELOC_TLV: {
                            int64_t in_add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                            int64_t diff;
                            if (is_dylib && gi < ctx->global_len && ctx->globals[gi].tlv_slot != UINT32_MAX) {
                                uint64_t target = ctx->out_secs[o_tlv_ptrs].vaddr + (uint64_t)ctx->globals[gi].tlv_slot * 8u;
                                diff = (int64_t)target + in_add - (int64_t)(P + 4u);
                            } else {
                                /* Relax `mov _tls@TLVP(%rip), %rD` (0x8B) -> `lea _tls(%rip), %rD` (0x8D) */
                                if (r->offset >= 2u && loc[-2] == 0x8Bu) loc[-2] = 0x8Du;
                                diff = (int64_t)S + in_add - (int64_t)(P + 4u);
                            }
                            if (!pir_ld_check_srange(ctx, o, diff, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)diff, false);
                            break;
                        }
                        default:
                            pir_ld_error(ctx, "'%s': unsupported x86-64 Mach-O reloc %u", o->path, r->type);
                            ok = false;
                            break;
                    }
                }
            }
        }
    }

    if (!ok) goto done;

    /* Locate entry point (_main) */
    const char *ename = ctx->entry_name ? ctx->entry_name : "_main";
    uint32_t egi = pir_ld_global_find(ctx, ename);
    if (egi == UINT32_MAX && ename[0] != '_') {
        char tmp[128];
        snprintf(tmp, sizeof(tmp), "_%s", ename);
        egi = pir_ld_global_find(ctx, tmp);
    }
    if (egi == UINT32_MAX || ctx->globals[egi].state != LD_G_DEFINED) {
        pir_ld_error(ctx, "undefined entry point '%s'", ename);
        ok = false;
        goto done;
    }
    uint64_t entry_off = ctx->globals[egi].value - text_base;

    /* 7. Build segment file image (PAGEZERO=0, TEXT, DATA_CONST, DATA) */
    PirByteBuf img = { 0 };
    pir_bb_zeros(&img, (size_t)linkedit_fileoff);

    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        const PirLdOutSec *os = &ctx->out_secs[i];
        if (!os->is_noload && os->len > 0u && os->buf) {
            memcpy(img.data + (size_t)os->file_off, os->buf, (size_t)os->len);
        }
    }

    /* 8. Encode LC_DYLD_CHAINED_FIXUPS & thread pointer chains through __DATA_CONST & __DATA */
    if (fix_len > 1u) qsort(fixups, fix_len, sizeof(MachoFixup), cmp_fixup_vaddr);

    bool need_addend64 = false;
    for (uint32_t i = 0u; i < imp_len; ++i) {
        if (imports[i].addend < 0 || imports[i].addend > 255) {
            need_addend64 = true;
            break;
        }
    }
    uint32_t imp_fmt = need_addend64 ? 3u : 1u; /* DYLD_CHAINED_IMPORT_ADDEND64 : DYLD_CHAINED_IMPORT */

    /* Build per-segment chained starts for [PAGEZERO, TEXT, (DC), (D), LINKEDIT] */
    struct {
        uint64_t vmaddr;
        uint64_t fileoff;
        uint64_t filesz;
        bool     has_fixups;
        PirByteBuf starts_seg;
    } seg_info[5];
    memset(seg_info, 0, sizeof(seg_info));
    uint32_t sidx_cnt = 0u;
    seg_info[sidx_cnt++].vmaddr = 0u; /* PAGEZERO */
    seg_info[sidx_cnt].vmaddr = text_base; seg_info[sidx_cnt].fileoff = 0u; seg_info[sidx_cnt].filesz = text_filesz; sidx_cnt++;
    if (has_dconst) {
        seg_info[sidx_cnt].vmaddr = dc_vmaddr; seg_info[sidx_cnt].fileoff = dc_fileoff; seg_info[sidx_cnt].filesz = dc_filesz; sidx_cnt++;
    }
    if (has_data) {
        seg_info[sidx_cnt].vmaddr = d_vmaddr; seg_info[sidx_cnt].fileoff = d_fileoff; seg_info[sidx_cnt].filesz = d_filesz; sidx_cnt++;
    }
    seg_info[sidx_cnt++].vmaddr = linkedit_vmaddr; /* LINKEDIT */

    for (uint32_t si = 2u; si + 1u < sidx_cnt; ++si) {
        uint64_t sv = seg_info[si].vmaddr;
        uint64_t sf = seg_info[si].fileoff;
        uint64_t sz = seg_info[si].filesz;
        uint32_t npages = (uint32_t)(sz / page_sz);
        if (npages == 0u) continue;
        uint16_t *pstart = (uint16_t *)malloc((size_t)npages * sizeof(uint16_t));
        if (!pstart) abort();
        for (uint32_t p = 0u; p < npages; ++p) pstart[p] = 0xFFFFu; /* DYLD_CHAINED_PTR_START_NONE */

        bool any = false;
        for (uint32_t p = 0u; p < npages; ++p) {
            uint64_t p_lo = sv + (uint64_t)p * page_sz;
            uint64_t p_hi = p_lo + page_sz;
            /* Find all fixups in [p_lo, p_hi) */
            uint32_t first = UINT32_MAX, last = UINT32_MAX;
            for (uint32_t fi = 0u; fi < fix_len; ++fi) {
                if (fixups[fi].vaddr >= p_lo && fixups[fi].vaddr < p_hi) {
                    if (first == UINT32_MAX) first = fi;
                    last = fi;
                }
            }
            if (first == UINT32_MAX) continue;
            any = true;
            pstart[p] = (uint16_t)(fixups[first].vaddr - p_lo);
            for (uint32_t fi = first; fi <= last; ++fi) {
                uint64_t next_stride = (fi < last) ? ((fixups[fi + 1u].vaddr - fixups[fi].vaddr) / 4u) : 0u;
                uint64_t word = 0u;
                if (fixups[fi].is_bind) {
                    uint64_t add8 = need_addend64 ? 0u : ((uint64_t)fixups[fi].addend & 0xFFu);
                    word = ((uint64_t)fixups[fi].imp_ord & 0xFFFFFFu)
                         | (add8 << 24u)
                         | ((next_stride & 0xFFFu) << 51u)
                         | (UINT64_C(1) << 63u);
                } else {
                    uint64_t target_off = fixups[fi].target_va - text_base;
                    word = (target_off & UINT64_C(0xFFFFFFFFF))
                         | ((next_stride & 0xFFFu) << 51u);
                }
                uint64_t foff = sf + (fixups[fi].vaddr - sv);
                pir_buf_patch_u64(img.data + (size_t)foff, word, false);
            }
        }
        if (any) {
            seg_info[si].has_fixups = true;
            PirByteBuf *sb = &seg_info[si].starts_seg;
            uint32_t struct_sz = (uint32_t)pir_align_up_u64(22u + (uint64_t)npages * 2u, 4u);
            pir_bb_u32_le(sb, struct_sz);
            pir_bb_u16_le(sb, (uint16_t)page_sz);
            pir_bb_u16_le(sb, 6u); /* DYLD_CHAINED_PTR_64_OFFSET */
            pir_bb_u64_le(sb, sv - text_base);
            pir_bb_u32_le(sb, 0u); /* max_valid_pointer */
            pir_bb_u16_le(sb, (uint16_t)npages);
            for (uint32_t p = 0u; p < npages; ++p) pir_bb_u16_le(sb, pstart[p]);
            pir_bb_align(sb, 4u);
        }
        free(pstart);
    }

    PirByteBuf cf = { 0 };
    uint32_t starts_off = 32u;
    pir_bb_zeros(&cf, starts_off); /* dyld_chained_fixups_header (28B -> aligned 32B) */
    pir_bb_u32_le(&cf, sidx_cnt);
    size_t seg_offs_pos = cf.len;
    pir_bb_zeros(&cf, (size_t)sidx_cnt * 4u);
    for (uint32_t si = 0u; si < sidx_cnt; ++si) {
        if (seg_info[si].has_fixups) {
            uint32_t rel = (uint32_t)(cf.len - starts_off);
            pir_buf_patch_u32(cf.data + seg_offs_pos + (size_t)si * 4u, rel, false);
            pir_bb_append(&cf, seg_info[si].starts_seg.data, seg_info[si].starts_seg.len);
        }
        free(seg_info[si].starts_seg.data);
    }
    pir_bb_align(&cf, 8u);
    uint32_t imports_off = (uint32_t)cf.len;
    PirByteBuf imp_syms = { 0 };
    pir_bb_u8(&imp_syms, 0u);
    for (uint32_t i = 0u; i < imp_len; ++i) {
        uint32_t noff = (uint32_t)imp_syms.len;
        pir_bb_append(&imp_syms, imports[i].name, strlen(imports[i].name) + 1u);
        if (need_addend64) {
            uint64_t w0 = ((uint64_t)imports[i].lib_ordinal & 0xFFFFu)
                        | ((imports[i].weak_import ? UINT64_C(1) : UINT64_C(0)) << 16u)
                        | ((uint64_t)noff << 32u);
            pir_bb_u64_le(&cf, w0);
            pir_bb_u64_le(&cf, (uint64_t)imports[i].addend);
        } else {
            uint32_t w = ((uint32_t)imports[i].lib_ordinal & 0xFFu)
                       | ((imports[i].weak_import ? 1u : 0u) << 8u)
                       | ((noff & 0x7FFFFFu) << 9u);
            pir_bb_u32_le(&cf, w);
        }
    }
    uint32_t symbols_off = (uint32_t)cf.len;
    pir_bb_append(&cf, imp_syms.data, imp_syms.len);
    pir_bb_align(&cf, 8u);
    /* Patch dyld_chained_fixups_header */
    pir_buf_patch_u32(cf.data + 0u,  0u,          false); /* fixups_version */
    pir_buf_patch_u32(cf.data + 4u,  starts_off,  false);
    pir_buf_patch_u32(cf.data + 8u,  imports_off, false);
    pir_buf_patch_u32(cf.data + 12u, symbols_off, false);
    pir_buf_patch_u32(cf.data + 16u, imp_len,     false);
    pir_buf_patch_u32(cf.data + 20u, imp_fmt,     false);
    pir_buf_patch_u32(cf.data + 24u, 0u,          false); /* symbols_format */
    free(imp_syms.data);

    /* 9. Build minimal LC_DYLD_EXPORTS_TRIE (exports resolved entry symbol) */
    const char *exp_name = ctx->globals[egi].name;
    PirByteBuf trie = { 0 };
    pir_bb_u8(&trie, 0u); /* root terminal size = 0 */
    pir_bb_u8(&trie, 1u); /* 1 child: resolved entry symbol (e.g. "_main") */
    pir_bb_append(&trie, exp_name, strlen(exp_name) + 1u);
    /* Solve exact ULEB128 byte length for child_pos = trie.len + uleb_size(child_pos) */
    uint64_t base_pos = (uint64_t)trie.len;
    uint64_t uleb_len = 1u;
    for (;;) {
        uint64_t cand = base_pos + uleb_len;
        uint64_t need = 1u;
        for (uint64_t tmp = cand >> 7u; tmp != 0u; tmp >>= 7u) need++;
        if (need == uleb_len) {
            pir_bb_uleb128(&trie, cand);
            break;
        }
        uleb_len = need;
    }
    PirByteBuf term = { 0 };
    pir_bb_uleb128(&term, 0u); /* flags = EXPORT_SYMBOL_FLAGS_KIND_REGULAR */
    pir_bb_uleb128(&term, entry_off);
    pir_bb_uleb128(&trie, term.len);
    pir_bb_append(&trie, term.data, term.len);
    pir_bb_u8(&trie, 0u); /* 0 children */
    pir_bb_align(&trie, 8u);
    free(term.data);

    /* 10. Build minimal LC_SYMTAB (exported defined globals with accurate 1-based n_sect) */
    PirByteBuf symtab = { 0 };
    PirByteBuf strtab = { 0 };
    pir_bb_u8(&strtab, 0u);
    uint32_t n_extdef = 0u;
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        const PirLdGlobal *g = &ctx->globals[i];
        if (g->state != LD_G_DEFINED) continue;
        if (g->obj_idx >= ctx->obj_len || g->sec_idx >= ctx->objs[g->obj_idx].sec_len) continue;
        int32_t os_idx = ctx->objs[g->obj_idx].secs[g->sec_idx].out_sec;
        if (os_idx < 0 || (uint32_t)os_idx >= ctx->out_sec_len) continue;
        uint32_t nsect_ord = osec_nsect[os_idx];
        uint8_t nsect = (nsect_ord > 0u && nsect_ord <= 255u) ? (uint8_t)nsect_ord : 1u;
        uint32_t sx = pir_bb_strtab_add(&strtab, g->name);
        pir_bb_u32_le(&symtab, sx);
        pir_bb_u8(&symtab, MACHO_N_SECT | MACHO_N_EXT);
        pir_bb_u8(&symtab, nsect);
        pir_bb_u16_le(&symtab, 0u);
        pir_bb_u64_le(&symtab, g->value);
        n_extdef++;
    }
    pir_bb_align(&strtab, 8u);

    /* 11. Append __LINKEDIT payloads to img */
    uint32_t cf_off = (uint32_t)img.len;
    pir_bb_append(&img, cf.data, cf.len);
    uint32_t trie_off = (uint32_t)img.len;
    pir_bb_append(&img, trie.data, trie.len);
    uint32_t sym_off = (uint32_t)img.len;
    pir_bb_append(&img, symtab.data, symtab.len);
    uint32_t str_off = (uint32_t)img.len;
    pir_bb_append(&img, strtab.data, strtab.len);
    pir_bb_align(&img, 16u);

    /* Reserve exact size of ad-hoc LC_CODE_SIGNATURE so load commands & __LINKEDIT are final BEFORE hashing! */
    uint32_t cs_off = (uint32_t)img.len;
    const char *ident = path_basename(ctx->output_path);
    size_t ident_len = strlen(ident) + 1u;
    uint32_t n_code_slots = (cs_off + 4095u) / 4096u;
    uint32_t cd_hdr_sz    = 88u;
    uint32_t cd_len       = cd_hdr_sz + (uint32_t)ident_len + n_code_slots * 32u;
    uint32_t cs_len       = 20u + cd_len; /* CS_SuperBlob(12) + 1 BlobIndex(8) + CodeDirectory */
    uint64_t linkedit_filesz = (uint64_t)(cs_off + cs_len) - linkedit_fileoff;
    uint64_t linkedit_vmsz   = pir_align_up_u64(linkedit_filesz, page_sz);

    /* 12. Write mach_header_64 + all Load Commands at offset 0 of img */
    PirByteBuf hdr = { 0 };
    uint32_t mh_flags = MACHO_MH_NOUNDEFS | MACHO_MH_DYLDLINK | MACHO_MH_TWOLEVEL | MACHO_MH_PIE |
                        (has_tlv ? MACHO_MH_HAS_TLV_DESCRIPTORS : 0u);
    pir_bb_u32_le(&hdr, MACHO_MAGIC_64);
    pir_bb_u32_le(&hdr, ctx->macho_cputype);
    pir_bb_u32_le(&hdr, ctx->macho_cpusubtype);
    pir_bb_u32_le(&hdr, MACHO_MH_EXECUTE);
    pir_bb_u32_le(&hdr, ncmds);
    pir_bb_u32_le(&hdr, sizeofcmds);
    pir_bb_u32_le(&hdr, mh_flags);
    pir_bb_u32_le(&hdr, 0u);

    /* __PAGEZERO */
    emit_macho_seg_cmd(&hdr, "__PAGEZERO", 0u, text_base, 0u, 0u, 0u, 0u, 0u, 0u);
    /* __TEXT */
    emit_macho_seg_cmd(&hdr, "__TEXT", text_base, text_vmsz, 0u, text_filesz, 5u, 5u, n_text, 0u);
    for (uint32_t i = 0u; i < n_text; ++i) {
        const PirLdOutSec *os = &ctx->out_secs[text_secs[i]];
        uint32_t r2 = ((int32_t)text_secs[i] == o_stubs) ? (is_arm64 ? 12u : 6u) : 0u;
        emit_macho_sec_hdr(&hdr, os, 0u, r2);
    }
    /* __DATA_CONST */
    if (has_dconst) {
        emit_macho_seg_cmd(&hdr, "__DATA_CONST", dc_vmaddr, dc_vmsz, dc_fileoff, dc_filesz, 3u, 3u, n_dconst, 0x10u);
        for (uint32_t i = 0u; i < n_dconst; ++i) {
            emit_macho_sec_hdr(&hdr, &ctx->out_secs[dconst_secs[i]], 0u, 0u);
        }
    }
    /* __DATA */
    if (has_data) {
        emit_macho_seg_cmd(&hdr, "__DATA", d_vmaddr, d_vmsz, d_fileoff, d_filesz, 3u, 3u, n_data, 0u);
        for (uint32_t i = 0u; i < n_data; ++i) {
            emit_macho_sec_hdr(&hdr, &ctx->out_secs[data_secs[i]], 0u, 0u);
        }
    }
    /* __LINKEDIT */
    emit_macho_seg_cmd(&hdr, "__LINKEDIT", linkedit_vmaddr, linkedit_vmsz,
                       linkedit_fileoff, linkedit_filesz, 1u, 1u, 0u, 0u);

    /* LC_DYLD_CHAINED_FIXUPS */
    pir_bb_u32_le(&hdr, MACHO_LC_DYLD_CHAINED_FIXUPS);
    pir_bb_u32_le(&hdr, 16u);
    pir_bb_u32_le(&hdr, cf_off);
    pir_bb_u32_le(&hdr, (uint32_t)cf.len);

    /* LC_DYLD_EXPORTS_TRIE */
    pir_bb_u32_le(&hdr, MACHO_LC_DYLD_EXPORTS_TRIE);
    pir_bb_u32_le(&hdr, 16u);
    pir_bb_u32_le(&hdr, trie_off);
    pir_bb_u32_le(&hdr, (uint32_t)trie.len);

    /* LC_SYMTAB */
    pir_bb_u32_le(&hdr, MACHO_LC_SYMTAB);
    pir_bb_u32_le(&hdr, 24u);
    pir_bb_u32_le(&hdr, sym_off);
    pir_bb_u32_le(&hdr, n_extdef);
    pir_bb_u32_le(&hdr, str_off);
    pir_bb_u32_le(&hdr, (uint32_t)strtab.len);

    /* LC_DYSYMTAB */
    pir_bb_u32_le(&hdr, MACHO_LC_DYSYMTAB);
    pir_bb_u32_le(&hdr, 80u);
    pir_bb_u32_le(&hdr, 0u);
    pir_bb_u32_le(&hdr, 0u);
    pir_bb_u32_le(&hdr, 0u);
    pir_bb_u32_le(&hdr, n_extdef);
    pir_bb_u32_le(&hdr, n_extdef);
    pir_bb_u32_le(&hdr, 0u);
    pir_bb_zeros(&hdr, 48u);

    /* LC_LOAD_DYLINKER */
    pir_bb_u32_le(&hdr, MACHO_LC_LOAD_DYLINKER);
    pir_bb_u32_le(&hdr, lc_dylinker_sz);
    pir_bb_u32_le(&hdr, 12u);
    pir_bb_append(&hdr, "/usr/lib/dyld", 14u);
    pir_bb_align(&hdr, 8u);

    /* LC_UUID (deterministic hash) */
    uint8_t uuid[16];
    uint8_t digest[32];
    sha256_hash(img.data + 32u + sizeofcmds, cs_off - (32u + sizeofcmds), digest);
    memcpy(uuid, digest, 16u);
    uuid[6] = (uint8_t)((uuid[6] & 0x0Fu) | 0x50u);
    uuid[8] = (uint8_t)((uuid[8] & 0x3Fu) | 0x80u);
    pir_bb_u32_le(&hdr, MACHO_LC_UUID);
    pir_bb_u32_le(&hdr, 24u);
    pir_bb_append(&hdr, uuid, 16u);

    /* LC_BUILD_VERSION */
    pir_bb_u32_le(&hdr, MACHO_LC_BUILD_VERSION);
    pir_bb_u32_le(&hdr, 24u);
    pir_bb_u32_le(&hdr, MACHO_PLATFORM_MACOS);
    pir_bb_u32_le(&hdr, ctx->macos_minos);
    pir_bb_u32_le(&hdr, ctx->macos_sdk);
    pir_bb_u32_le(&hdr, 0u);

    /* LC_SOURCE_VERSION */
    pir_bb_u32_le(&hdr, MACHO_LC_SOURCE_VERSION);
    pir_bb_u32_le(&hdr, 16u);
    pir_bb_u64_le(&hdr, 0u);

    /* LC_MAIN */
    pir_bb_u32_le(&hdr, MACHO_LC_MAIN);
    pir_bb_u32_le(&hdr, 24u);
    pir_bb_u64_le(&hdr, entry_off);
    pir_bb_u64_le(&hdr, 0u);

    /* LC_LOAD_DYLIB (ordinal 1 = libSystem.B.dylib, then remaining used dylibs) */
    for (uint32_t ord = 1u; ord <= n_used_dylibs; ++ord) {
        for (uint32_t i = 0u; i < ctx->dylib_len; ++i) {
            if (dylib_ord[i] != ord) continue;
            const PirLdDylib *d = &ctx->dylibs[i];
            uint32_t csz = (uint32_t)pir_align_up_u64(24u + strlen(d->install_name) + 1u, 8u);
            pir_bb_u32_le(&hdr, MACHO_LC_LOAD_DYLIB);
            pir_bb_u32_le(&hdr, csz);
            pir_bb_u32_le(&hdr, 24u); /* name offset */
            pir_bb_u32_le(&hdr, 2u);  /* timestamp */
            pir_bb_u32_le(&hdr, d->current_ver);
            pir_bb_u32_le(&hdr, d->compat_ver);
            pir_bb_append(&hdr, d->install_name, strlen(d->install_name) + 1u);
            pir_bb_align(&hdr, 8u);
            break;
        }
    }

    /* LC_CODE_SIGNATURE */
    pir_bb_u32_le(&hdr, MACHO_LC_CODE_SIGNATURE);
    pir_bb_u32_le(&hdr, 16u);
    pir_bb_u32_le(&hdr, cs_off);
    pir_bb_u32_le(&hdr, cs_len);

    memcpy(img.data, hdr.data, hdr.len);
    free(hdr.data);

    /* 13. Compute & append ad-hoc SHA-256 LC_CODE_SIGNATURE (Big-Endian SuperBlob + CodeDirectory) */
    pir_bb_u32_be(&img, 0xFADE0CC0u); /* CSMAGIC_EMBEDDED_SIGNATURE */
    pir_bb_u32_be(&img, cs_len);
    pir_bb_u32_be(&img, 1u);          /* count = 1 */
    pir_bb_u32_be(&img, 0u);          /* CSSLOT_CODEDIRECTORY */
    pir_bb_u32_be(&img, 20u);         /* offset to CodeDirectory */

    pir_bb_u32_be(&img, 0xFADE0C02u); /* CSMAGIC_CODEDIRECTORY */
    pir_bb_u32_be(&img, cd_len);
    pir_bb_u32_be(&img, 0x00020400u); /* version 2.4.0 (execSeg) */
    pir_bb_u32_be(&img, 0x00020002u); /* CS_ADHOC (0x2) | CS_LINKER_SIGNED (0x20000) */
    pir_bb_u32_be(&img, cd_hdr_sz + (uint32_t)ident_len); /* hashOffset */
    pir_bb_u32_be(&img, cd_hdr_sz);   /* identOffset */
    pir_bb_u32_be(&img, 0u);          /* nSpecialSlots */
    pir_bb_u32_be(&img, n_code_slots);
    pir_bb_u32_be(&img, cs_off);      /* codeLimit */
    pir_bb_u8(&img, 32u);             /* hashSize (SHA-256) */
    pir_bb_u8(&img, 2u);              /* hashType (SHA-256) */
    pir_bb_u8(&img, 0u);              /* platform */
    pir_bb_u8(&img, 12u);             /* pageSize = log2(4096) */
    pir_bb_u32_be(&img, 0u);          /* spare2 */
    pir_bb_u32_be(&img, 0u);          /* scatterOffset */
    pir_bb_u32_be(&img, 0u);          /* teamOffset */
    pir_bb_u32_be(&img, 0u);          /* spare3 */
    pir_bb_u64_be(&img, 0u);          /* codeLimit64 */
    pir_bb_u64_be(&img, 0u);          /* execSegBase */
    pir_bb_u64_be(&img, text_filesz); /* execSegLimit */
    pir_bb_u64_be(&img, 1u);          /* CS_EXECSEG_MAIN_BINARY */
    pir_bb_append(&img, ident, ident_len);

    for (uint32_t p = 0u; p < n_code_slots; ++p) {
        size_t p_off = (size_t)p * 4096u;
        size_t p_len = (p_off + 4096u <= cs_off) ? 4096u : (cs_off - p_off);
        uint8_t phash[32];
        sha256_hash(img.data + p_off, p_len, phash);
        pir_bb_append(&img, phash, 32u);
    }

    ok = pir_obj_write_exec_file(ctx->output_path, img.data, img.len);
    if (!ok) pir_ld_error(ctx, "cannot write Mach-O executable '%s'", ctx->output_path);

    free(img.data);
    free(cf.data);
    free(trie.data);
    free(symtab.data);
    free(strtab.data);

done:
    for (uint32_t i = 0u; i < imp_len; ++i) free(imports[i].name);
    free(imports);
    free(fixups);
    free(reqs);
    free(dylib_ord);
    free(text_secs);
    free(dconst_secs);
    free(data_secs);
    free(osec_nsect);
    return ok;
}
