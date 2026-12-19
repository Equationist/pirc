/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "interp/interp.h"
#include "lower/lower.h"

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PIR_MAX_CALL_DEPTH 1024u
#define PIR_MAX_ALLOC_SIZE (UINT64_C(1) << 30)

/* =========================================================================
 * Diagnostics & Provenance Memory Engine
 * ========================================================================= */

void pir_interp_fail(PirInterp *it, PirInterpStatus st, const char *fmt, ...) {
    if (it->status != PIR_INTERP_OK) return;
    it->status = st;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(it->err_msg, sizeof(it->err_msg), fmt, ap);
    va_end(ap);
}

static uint64_t align_up_u64(uint64_t v, uint64_t align) {
    uint64_t m = align - 1u;
    return (v + m) & ~m;
}

uint32_t pir_interp_alloc_new(PirInterp *it, size_t size, uint32_t align,
                              bool readonly, bool is_heap, bool zero_init) {
    if ((uint64_t)size > PIR_MAX_ALLOC_SIZE) {
        if (!is_heap) {
            pir_interp_fail(it, PIR_INTERP_ERR, "allocation size %zu exceeds interpreter limit", size);
        }
        return 0u;
    }
    if (align == 0u) align = 1u;
    uint64_t a_align = (it->ptr_bytes == 2u)
                       ? (align < 2u ? 2u : (uint64_t)align)
                       : (align < 16u ? 16u : (uint64_t)align);
    if (it->next_addr > UINT64_MAX - a_align) {
        if (!is_heap) {
            pir_interp_fail(it, PIR_INTERP_ERR, "interpreter virtual address space exhausted");
        }
        return 0u;
    }
    uint64_t base = align_up_u64(it->next_addr, a_align);
    uint64_t guard = (it->ptr_bytes == 2u) ? 16u : 4096u;
    uint64_t span = (uint64_t)size + guard;
    if (span < (uint64_t)size || base > UINT64_MAX - span ||
        (it->ptr_bytes == 2u && base + span > UINT16_MAX) ||
        (it->ptr_bytes == 4u && base + span > UINT32_MAX)) {
        if (!is_heap) {
            pir_interp_fail(it, PIR_INTERP_ERR, "interpreter virtual address space exhausted");
        }
        return 0u;
    }
    it->next_addr = base + span; /* Guard gap prevents cross-object aliasing */

    PirAlloc al;
    memset(&al, 0, sizeof(al));
    size_t alloc_sz = size > 0u ? size : 1u;
    al.bytes        = (uint8_t *)calloc(alloc_sz, 1u);
    al.init_bits    = (uint8_t *)calloc(alloc_sz, 1u);
    if (!al.bytes || !al.init_bits) {
        free(al.bytes);
        free(al.init_bits);
        if (!is_heap) {
            pir_interp_fail(it, PIR_INTERP_ERR, "out of memory allocating %zu bytes", size);
        }
        return 0u;
    }
    if (zero_init && size > 0u) {
        memset(al.init_bits, 1, size);
    }
    al.size         = size;
    al.base_addr    = base;
    al.alive        = true;
    al.readonly     = readonly;
    al.is_heap      = is_heap;
    al.func_id      = PIR_INVALID_ID;

    uint32_t id = it->allocs.len;
    PIR_VEC_PUSH(&it->allocs, al);
    return id;
}

uint64_t pir_interp_ptr_to_int(const PirInterp *it, PirPtr p) {
    uint64_t pmask = (it->ptr_bytes >= 8u) ? UINT64_MAX : (((uint64_t)1u << (it->ptr_bytes * 8u)) - 1u);
    if ((p.alloc_id & 0x80000000u) != 0u) {
        /* Preserve frame_id + token_id for stacksave sentinel pointers. */
        uint64_t fid = (uint64_t)(p.alloc_id & 0x7FFFFFFFu);
        uint64_t tok = (uint64_t)p.offset & 0xFFFFFFFFu;
        return ((fid << 32u) | tok) & pmask;
    }
    if (p.alloc_id == 0u || p.alloc_id >= it->allocs.len) {
        return (uint64_t)p.offset & pmask;
    }
    return (it->allocs.data[p.alloc_id].base_addr + (uint64_t)p.offset) & pmask;
}

PirPtr pir_interp_int_to_ptr(PirInterp *it, uint64_t addr) {
    uint64_t pmask = (it->ptr_bytes >= 8u) ? UINT64_MAX : (((uint64_t)1u << (it->ptr_bytes * 8u)) - 1u);
    addr &= pmask;
    PirPtr res = { 0u, 0 };
    if (addr == 0u) return res;
    for (uint32_t i = 1u; i < it->allocs.len; ++i) {
        const PirAlloc *a = &it->allocs.data[i];
        uint64_t base = a->base_addr & pmask;
        if (addr >= base && addr <= base + (uint64_t)a->size) {
            res.alloc_id = i;
            res.offset   = (int64_t)(addr - base);
            return res;
        }
    }
    /* Fallback: recover provenance for wrapping OOB pointers within the 2048B half-guard window
     * (e.g. `ptr_add %arr, -8` round-tripped through byval/retbuf integer register packing). */
    int64_t half_guard = (it->ptr_bytes == 2u) ? 8 : 2048;
    for (uint32_t i = 1u; i < it->allocs.len; ++i) {
        const PirAlloc *a = &it->allocs.data[i];
        uint64_t base = a->base_addr & pmask;
        int64_t rel = (it->ptr_bytes == 2u)
                      ? (int64_t)(int16_t)((uint16_t)addr - (uint16_t)base)
                      : (it->ptr_bytes == 4u)
                      ? (int64_t)(int32_t)((uint32_t)addr - (uint32_t)base)
                      : (int64_t)(addr - base);
        if (rel >= -half_guard && rel <= (int64_t)a->size + half_guard) {
            res.alloc_id = i;
            res.offset   = rel;
            return res;
        }
    }
    res.alloc_id = 0u;
    res.offset   = (int64_t)addr;
    return res;
}

bool pir_interp_check_access(PirInterp *it, PirPtr p, size_t size,
                             uint32_t align, bool is_write, bool check_init) {
    if (p.alloc_id == 0u) {
        pir_interp_fail(it, PIR_INTERP_UB, "null pointer dereference");
        return false;
    }
    if (p.alloc_id >= it->allocs.len) {
        pir_interp_fail(it, PIR_INTERP_UB, "invalid allocation id %u", p.alloc_id);
        return false;
    }
    const PirAlloc *a = &it->allocs.data[p.alloc_id];
    if (!a->alive) {
        pir_interp_fail(it, PIR_INTERP_UB, "use_after_free on allocation %u", p.alloc_id);
        return false;
    }
    if (a->is_func) {
        pir_interp_fail(it, PIR_INTERP_UB, "cannot load/store function pointer");
        return false;
    }
    if (is_write && a->readonly) {
        pir_interp_fail(it, PIR_INTERP_UB, "write to read-only memory");
        return false;
    }
    if (p.offset < 0 || (uint64_t)p.offset > (uint64_t)a->size ||
        (uint64_t)size > (uint64_t)a->size - (uint64_t)p.offset) {
        pir_interp_fail(it, PIR_INTERP_UB,
                        "out_of_bounds memory access (offset %" PRId64 ", size %zu, alloc size %zu)",
                        p.offset, size, a->size);
        return false;
    }
    if (align > 1u && !(it->target && it->target->arch == PIR_ARCH_AVR)) {
        uint64_t addr = a->base_addr + (uint64_t)p.offset;
        if ((addr % (uint64_t)align) != 0u) {
            pir_interp_fail(it, PIR_INTERP_UB,
                            "alignment violation (offset %" PRId64 ", required align %u)",
                            p.offset, align);
            return false;
        }
    }
    if (check_init) {
        size_t off = (size_t)p.offset;
        for (size_t i = 0u; i < size; ++i) {
            if (a->init_bits[off + i] == 0u) {
                pir_interp_fail(it, PIR_INTERP_UB,
                                "uninitialized memory read at offset %zu", off + i);
                return false;
            }
        }
    }
    return true;
}

void pir_interp_clear_ptr_tags(PirAlloc *a, size_t off, size_t size, uint8_t ptr_bytes) {
    for (uint32_t i = 0u; i < a->ptr_tags.len; ) {
        size_t to = a->ptr_tags.data[i].byte_off;
        if (to + ptr_bytes > off && to < off + size) {
            a->ptr_tags.data[i] = a->ptr_tags.data[--a->ptr_tags.len];
        } else {
            i++;
        }
    }
}

bool pir_ptr_offset_checked(PirInterp *it, PirPtr base, int64_t delta, PirPtr *out) {
    if ((delta > 0 && base.offset > INT64_MAX - delta) ||
        (delta < 0 && base.offset < INT64_MIN - delta)) {
        pir_interp_fail(it, PIR_INTERP_UB, "pointer offset overflow");
        return false;
    }
    out->alloc_id = base.alloc_id;
    out->offset   = base.offset + delta;
    return true;
}

bool pir_interp_mem_read(PirInterp *it, PirPtr p, void *dst, size_t size, uint32_t align) {
    if (!pir_interp_check_access(it, p, size, align, false, true)) return false;
    memcpy(dst, it->allocs.data[p.alloc_id].bytes + p.offset, size);
    return true;
}

bool pir_interp_mem_write(PirInterp *it, PirPtr p, const void *src, size_t size, uint32_t align) {
    if (!pir_interp_check_access(it, p, size, align, true, false)) return false;
    PirAlloc *a = &it->allocs.data[p.alloc_id];
    size_t off = (size_t)p.offset;
    memcpy(a->bytes + off, src, size);
    memset(a->init_bits + off, 1, size);
    pir_interp_clear_ptr_tags(a, off, size, it->ptr_bytes);
    return true;
}

static void bswap_inplace(uint8_t *buf, size_t sz) {
    for (size_t i = 0u; i < sz / 2u; ++i) {
        uint8_t t = buf[i];
        buf[i] = buf[sz - 1u - i];
        buf[sz - 1u - i] = t;
    }
}

static bool interp_is_be(const PirInterp *it) {
    return it->target && it->target->is_big_endian;
}

static void interp_endian_conv(const PirInterp *it, uint8_t *buf, PirType ty) {
    if (!interp_is_be(it)) return;
    if (ty.kind == PIR_TYPE_SCALAR) {
        size_t sz = (size_t)(pir_scalar_bits(ty.u.scalar, it->ptr_bytes) / 8u);
        if (sz > 1u && sz <= 16u) bswap_inplace(buf, sz);
    } else if (ty.kind == PIR_TYPE_VECTOR) {
        uint32_t lanes = pir_vec_lanes(ty.u.vec);
        size_t esz = (size_t)(pir_scalar_bits(pir_vec_elem_scalar(ty.u.vec), it->ptr_bytes) / 8u);
        if (esz > 1u) {
            for (uint32_t l = 0u; l < lanes; ++l) {
                bswap_inplace(buf + (size_t)l * esz, esz);
            }
        }
    }
}

static uint64_t byte_mask_u64(size_t n) {
    return (n >= 64u) ? UINT64_MAX : (((uint64_t)1u << n) - 1u);
}

static uint64_t pack_uninit_mask(const uint8_t *init_arr, size_t sz) {
    uint64_t um = 0u;
    for (size_t i = 0u; i < sz && i < 64u; ++i) {
        if (init_arr[i] == 0u) {
            um |= (UINT64_C(1) << i);
        }
    }
    return um;
}

static void unpack_init_arr(uint64_t uninit_mask, uint8_t *init_arr, size_t sz) {
    for (size_t i = 0u; i < sz && i < 64u; ++i) {
        init_arr[i] = (uint8_t)(((uninit_mask & (UINT64_C(1) << i)) != 0u) ? 0u : 1u);
    }
}

static bool interp_require_init(PirInterp *it, const PirVal *v) {
    if (v->uninit_mask != 0u) {
        pir_interp_fail(it, PIR_INTERP_UB, "uninitialized memory read");
        return false;
    }
    return true;
}

static bool interp_mem_read_with_init(PirInterp *it, PirPtr p, void *dst,
                                      uint8_t *init_out, size_t size, uint32_t align) {
    if (!pir_interp_check_access(it, p, size, align, false, false)) return false;
    const PirAlloc *a = &it->allocs.data[p.alloc_id];
    size_t off = (size_t)p.offset;
    memcpy(dst, a->bytes + off, size);
    memcpy(init_out, a->init_bits + off, size);
    return true;
}

static bool interp_mem_write_with_init(PirInterp *it, PirPtr p, const void *src,
                                       const uint8_t *init_in, size_t size, uint32_t align) {
    if (!pir_interp_check_access(it, p, size, align, true, false)) return false;
    PirAlloc *a = &it->allocs.data[p.alloc_id];
    size_t off = (size_t)p.offset;
    memcpy(a->bytes + off, src, size);
    memcpy(a->init_bits + off, init_in, size);
    pir_interp_clear_ptr_tags(a, off, size, it->ptr_bytes);
    return true;
}

static bool interp_mem_read_ptr_val(PirInterp *it, PirPtr p, PirVal *out, uint32_t align) {
    uint8_t pb = it->ptr_bytes;
    uint8_t raw[8];
    uint8_t init_arr[8];
    memset(raw, 0, sizeof(raw));
    memset(init_arr, 1, sizeof(init_arr));
    if (!interp_mem_read_with_init(it, p, raw, init_arr, pb, align)) return false;
    if (interp_is_be(it) && pb > 1u) {
        bswap_inplace(raw, pb);
        bswap_inplace(init_arr, pb);
    }
    memcpy(out->bytes, raw, pb);
    out->uninit_mask = pack_uninit_mask(init_arr, pb);
    if (out->uninit_mask != 0u) {
        out->ptr.alloc_id = 0u;
        out->ptr.offset   = 0;
        return true;
    }
    uint64_t addr = 0u;
    memcpy(&addr, raw, pb);
    const PirAlloc *a = &it->allocs.data[p.alloc_id];
    size_t off = (size_t)p.offset;
    for (uint32_t i = 0u; i < a->ptr_tags.len; ++i) {
        if (a->ptr_tags.data[i].byte_off == off) {
            out->ptr = a->ptr_tags.data[i].ptr;
            return true;
        }
    }
    out->ptr = pir_interp_int_to_ptr(it, addr);
    return true;
}

static bool interp_mem_write_ptr_val(PirInterp *it, PirPtr p, const PirVal *val, uint32_t align) {
    if (val->uninit_mask == 0u) {
        return pir_interp_mem_write_ptr(it, p, val->ptr, align);
    }
    uint8_t pb = it->ptr_bytes;
    uint8_t raw[8];
    uint8_t init_arr[8];
    memcpy(raw, val->bytes, pb);
    unpack_init_arr(val->uninit_mask, init_arr, pb);
    if (interp_is_be(it) && pb > 1u) {
        bswap_inplace(raw, pb);
        bswap_inplace(init_arr, pb);
    }
    return interp_mem_write_with_init(it, p, raw, init_arr, pb, align);
}

static bool interp_mem_write_val(PirInterp *it, PirPtr p, const PirVal *val,
                                 size_t sz, uint32_t align, bool apply_endian) {
    uint8_t tmp[64];
    uint8_t init_arr[64];
    memcpy(tmp, val->bytes, sz);
    unpack_init_arr(val->uninit_mask, init_arr, sz);
    if (apply_endian) {
        interp_endian_conv(it, tmp, val->ty);
        interp_endian_conv(it, init_arr, val->ty);
    }
    return interp_mem_write_with_init(it, p, tmp, init_arr, sz, align);
}

static bool interp_combine_bitwise_uninit(PirInterp *it, PirOpcode op,
                                          const PirVal *a, const PirVal *b,
                                          size_t total_bytes, uint64_t *out_um) {
    uint64_t um = 0u;
    for (size_t i = 0u; i < total_bytes && i < 64u; ++i) {
        bool ua = ((a->uninit_mask >> i) & 1u) != 0u;
        bool ub = ((b->uninit_mask >> i) & 1u) != 0u;
        if (!ua && !ub) continue;
        if (op == PIR_OP_AND) {
            if ((!ua && a->bytes[i] == 0x00u) || (!ub && b->bytes[i] == 0x00u)) {
                continue; /* 0x00 & uninit == initialized 0x00 */
            }
            if ((!ua && a->bytes[i] == 0xFFu) || (!ub && b->bytes[i] == 0xFFu)) {
                um |= (UINT64_C(1) << i); /* 0xFF & uninit == uninit */
                continue;
            }
        } else { /* PIR_OP_OR */
            if ((!ua && a->bytes[i] == 0xFFu) || (!ub && b->bytes[i] == 0xFFu)) {
                continue; /* 0xFF | uninit == initialized 0xFF */
            }
            if ((!ua && a->bytes[i] == 0x00u) || (!ub && b->bytes[i] == 0x00u)) {
                um |= (UINT64_C(1) << i); /* 0x00 | uninit == uninit */
                continue;
            }
        }
        pir_interp_fail(it, PIR_INTERP_UB, "uninitialized memory read");
        return false;
    }
    *out_um = um;
    return true;
}

bool pir_interp_mem_write_ptr(PirInterp *it, PirPtr p, PirPtr val, uint32_t align) {
    uint8_t pb = it->ptr_bytes;
    uint64_t addr = pir_interp_ptr_to_int(it, val);
    uint8_t raw[8];
    memcpy(raw, &addr, 8u);
    if (interp_is_be(it) && pb > 1u) bswap_inplace(raw, pb);
    if (!pir_interp_mem_write(it, p, raw, pb, align)) return false;
    PirAlloc *a = &it->allocs.data[p.alloc_id];
    PirPtrTag tag = { (size_t)p.offset, val };
    PIR_VEC_PUSH(&a->ptr_tags, tag);
    return true;
}

bool pir_interp_mem_read_ptr(PirInterp *it, PirPtr p, PirPtr *out, uint32_t align) {
    uint8_t pb = it->ptr_bytes;
    uint8_t raw[8];
    memset(raw, 0, sizeof(raw));
    if (!pir_interp_mem_read(it, p, raw, pb, align)) return false;
    if (interp_is_be(it) && pb > 1u) bswap_inplace(raw, pb);
    uint64_t addr = 0u;
    memcpy(&addr, raw, pb);
    const PirAlloc *a = &it->allocs.data[p.alloc_id];
    size_t off = (size_t)p.offset;
    for (uint32_t i = 0u; i < a->ptr_tags.len; ++i) {
        if (a->ptr_tags.data[i].byte_off == off) {
            *out = a->ptr_tags.data[i].ptr;
            return true;
        }
    }
    *out = pir_interp_int_to_ptr(it, addr);
    return true;
}

bool pir_interp_mem_copy(PirInterp *it, PirPtr dst, PirPtr src, size_t len, bool overlap_ok) {
    if (len == 0u) return true;
    if (!pir_interp_check_access(it, src, len, 1u, false, false)) return false;
    if (!pir_interp_check_access(it, dst, len, 1u, true, false)) return false;
    if (!overlap_ok && dst.alloc_id == src.alloc_id) {
        size_t d0 = (size_t)dst.offset, s0 = (size_t)src.offset;
        if (d0 < s0 + len && s0 < d0 + len) {
            pir_interp_fail(it, PIR_INTERP_UB, "overlapping memcpy");
            return false;
        }
    }
    PirAlloc *da = &it->allocs.data[dst.alloc_id];
    const PirAlloc *sa = &it->allocs.data[src.alloc_id];
    size_t doff = (size_t)dst.offset;
    size_t soff = (size_t)src.offset;

    /* Snapshot complete ptr tags in source range before mutating destination. */
    PIR_VEC(PirPtrTag) moved = {0};
    for (uint32_t i = 0u; i < sa->ptr_tags.len; ++i) {
        size_t to = sa->ptr_tags.data[i].byte_off;
        if (to >= soff && to + it->ptr_bytes <= soff + len) {
            PirPtrTag nt = { doff + (to - soff), sa->ptr_tags.data[i].ptr };
            PIR_VEC_PUSH(&moved, nt);
        }
    }
    memmove(da->bytes + doff, sa->bytes + soff, len);
    memmove(da->init_bits + doff, sa->init_bits + soff, len);
    pir_interp_clear_ptr_tags(da, doff, len, it->ptr_bytes);
    for (uint32_t i = 0u; i < moved.len; ++i) {
        PIR_VEC_PUSH(&da->ptr_tags, moved.data[i]);
    }
    PIR_VEC_FREE(&moved);
    return true;
}

/* =========================================================================
 * Scalar & Lane Helpers (Zero Host-C UB)
 * ========================================================================= */

static size_t type_byte_size(PirType ty, uint8_t ptr_bytes) {
    return (size_t)(pir_type_bits(ty, ptr_bytes) / 8u);
}

static uint64_t width_mask(unsigned bits) {
    return (bits >= 64u) ? UINT64_MAX : (((uint64_t)1u << bits) - 1u);
}

static int64_t sext_u64(uint64_t x, unsigned bits) {
    x &= width_mask(bits);
    if (bits < 64u && (x & ((uint64_t)1u << (bits - 1u))) != 0u) {
        x |= ~width_mask(bits);
    }
    return (int64_t)x;
}

static int64_t smin_bits(unsigned bits) {
    return (bits == 64u) ? INT64_MIN : -(int64_t)((uint64_t)1u << (bits - 1u));
}

static int64_t smax_bits(unsigned bits) {
    return (bits == 64u) ? INT64_MAX : (int64_t)(((uint64_t)1u << (bits - 1u)) - 1u);
}

uint64_t pir_val_get_u64(const PirVal *v) {
    uint64_t x = 0u;
    if (v->ty.kind == PIR_TYPE_SCALAR) {
        switch (v->ty.u.scalar) {
            case PIR_SCALAR_I8:  { uint8_t  b = 0u; memcpy(&b, v->bytes, 1u); return b; }
            case PIR_SCALAR_I16: { uint16_t b = 0u; memcpy(&b, v->bytes, 2u); return b; }
            case PIR_SCALAR_I32: { uint32_t b = 0u; memcpy(&b, v->bytes, 4u); return b; }
            case PIR_SCALAR_I64: { memcpy(&x, v->bytes, 8u); return x; }
            case PIR_SCALAR_F32: { uint32_t b = 0u; memcpy(&b, v->bytes, 4u); return b; }
            case PIR_SCALAR_F64: { memcpy(&x, v->bytes, 8u); return x; }
            case PIR_SCALAR_VOID: case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16:
            case PIR_SCALAR_PTR:  case PIR_SCALAR_VALIST:
                return 0u;
        }
    }
    return 0u;
}

void pir_val_set_u64(PirVal *v, PirType ty, uint64_t x) {
    memset(v, 0, sizeof(*v));
    v->ty = ty;
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  { uint8_t  b = (uint8_t)x;  memcpy(v->bytes, &b, 1u); break; }
            case PIR_SCALAR_I16: { uint16_t b = (uint16_t)x; memcpy(v->bytes, &b, 2u); break; }
            case PIR_SCALAR_I32: case PIR_SCALAR_F32:
                                 { uint32_t b = (uint32_t)x; memcpy(v->bytes, &b, 4u); break; }
            case PIR_SCALAR_I64: case PIR_SCALAR_F64:
                                 { memcpy(v->bytes, &x, 8u); break; }
            case PIR_SCALAR_VOID: case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16:
            case PIR_SCALAR_PTR:  case PIR_SCALAR_VALIST:
                break;
        }
    }
}

static uint64_t read_lane_u64(const PirVal *v, uint32_t lane, unsigned elem_bits) {
    size_t sz = elem_bits / 8u;
    uint64_t x = 0u;
    memcpy(&x, v->bytes + lane * sz, sz);
    return x;
}

static void write_lane_u64(PirVal *v, uint32_t lane, unsigned elem_bits, uint64_t x) {
    size_t sz = elem_bits / 8u;
    x &= width_mask(elem_bits);
    memcpy(v->bytes + lane * sz, &x, sz);
}

static double read_lane_f64(const PirVal *v, uint32_t lane, PirScalarType sc) {
    if (sc == PIR_SCALAR_F32) {
        float f = 0.0f;
        memcpy(&f, v->bytes + lane * 4u, 4u);
        return (double)f;
    }
    double d = 0.0;
    memcpy(&d, v->bytes + lane * 8u, 8u);
    return d;
}

static void write_lane_f64(PirVal *v, uint32_t lane, PirScalarType sc, double d) {
    if (sc == PIR_SCALAR_F32) {
        float f = (float)d;
        memcpy(v->bytes + lane * 4u, &f, 4u);
    } else {
        memcpy(v->bytes + lane * 8u, &d, 8u);
    }
}

/* Portable 64x64 -> 128-bit unsigned multiply using 32-bit partial products. */
static void mul_u64_wide(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi) {
    uint64_t a0 = (uint32_t)a, a1 = a >> 32u;
    uint64_t b0 = (uint32_t)b, b1 = b >> 32u;
    uint64_t p00 = a0 * b0;
    uint64_t p01 = a0 * b1;
    uint64_t p10 = a1 * b0;
    uint64_t p11 = a1 * b1;
    uint64_t mid = (p00 >> 32u) + (uint32_t)p01 + (uint32_t)p10;
    *lo = (p00 & 0xFFFFFFFFu) | (mid << 32u);
    *hi = p11 + (p01 >> 32u) + (p10 >> 32u) + (mid >> 32u);
}

static void mul_s64_wide(int64_t sa, int64_t sb, uint64_t *lo, uint64_t *hi) {
    uint64_t ua = (uint64_t)sa, ub = (uint64_t)sb;
    mul_u64_wide(ua, ub, lo, hi);
    if (sa < 0) *hi -= ub;
    if (sb < 0) *hi -= ua;
}

static bool eval_int_binop_lane(PirInterp *it, PirOpcode op, uint32_t flags,
                                unsigned bits, uint64_t ua, uint64_t ub, uint64_t *out) {
    uint64_t mask = width_mask(bits);
    ua &= mask;
    ub &= mask;
    int64_t sa = sext_u64(ua, bits);
    int64_t sb = sext_u64(ub, bits);

    if (op == PIR_OP_ADD) {
        uint64_t res = (ua + ub) & mask;
        bool ovf_u = (bits == 64u) ? (res < ua) : ((ua + ub) > mask);
        int64_t sr = sext_u64(res, bits);
        bool ovf_s = ((sa > 0 && sb > 0 && sr < 0) || (sa < 0 && sb < 0 && sr >= 0));
        if ((flags & PIR_FLAG_TRAP_S) && ovf_s)   { pir_interp_fail(it, PIR_INTERP_TRAP, "signed_overflow in add"); return false; }
        if ((flags & PIR_FLAG_TRAP_U) && ovf_u)   { pir_interp_fail(it, PIR_INTERP_TRAP, "unsigned_overflow in add"); return false; }
        if ((flags & PIR_FLAG_UNSAFE_S) && ovf_s) { pir_interp_fail(it, PIR_INTERP_UB, "signed_overflow in add [unsafe_s]"); return false; }
        if ((flags & PIR_FLAG_UNSAFE_U) && ovf_u) { pir_interp_fail(it, PIR_INTERP_UB, "unsigned_overflow in add [unsafe_u]"); return false; }
        *out = res;
        return true;
    }
    if (op == PIR_OP_SUB) {
        uint64_t res = (ua - ub) & mask;
        bool ovf_u = (ua < ub);
        int64_t sr = sext_u64(res, bits);
        bool ovf_s = ((sa >= 0 && sb < 0 && sr < 0) || (sa < 0 && sb > 0 && sr >= 0));
        if ((flags & PIR_FLAG_TRAP_S) && ovf_s)   { pir_interp_fail(it, PIR_INTERP_TRAP, "signed_overflow in sub"); return false; }
        if ((flags & PIR_FLAG_TRAP_U) && ovf_u)   { pir_interp_fail(it, PIR_INTERP_TRAP, "unsigned_overflow in sub"); return false; }
        if ((flags & PIR_FLAG_UNSAFE_S) && ovf_s) { pir_interp_fail(it, PIR_INTERP_UB, "signed_overflow in sub [unsafe_s]"); return false; }
        if ((flags & PIR_FLAG_UNSAFE_U) && ovf_u) { pir_interp_fail(it, PIR_INTERP_UB, "unsigned_overflow in sub [unsafe_u]"); return false; }
        *out = res;
        return true;
    }
    if (op == PIR_OP_MUL) {
        uint64_t lo = 0u, hi = 0u;
        mul_u64_wide(ua, ub, &lo, &hi);
        uint64_t res = lo & mask;
        bool ovf_u = (bits == 64u) ? (hi != 0u) : (lo > mask);
        uint64_t slo = 0u, shi = 0u;
        mul_s64_wide(sa, sb, &slo, &shi);
        int64_t sr = sext_u64(slo, bits);
        bool ovf_s = (bits == 64u) ? ((int64_t)shi != (sr < 0 ? -1 : 0))
                                   : ((int64_t)slo < smin_bits(bits) || (int64_t)slo > smax_bits(bits));
        if ((flags & PIR_FLAG_TRAP_S) && ovf_s)   { pir_interp_fail(it, PIR_INTERP_TRAP, "signed_overflow in mul"); return false; }
        if ((flags & PIR_FLAG_TRAP_U) && ovf_u)   { pir_interp_fail(it, PIR_INTERP_TRAP, "unsigned_overflow in mul"); return false; }
        if ((flags & PIR_FLAG_UNSAFE_S) && ovf_s) { pir_interp_fail(it, PIR_INTERP_UB, "signed_overflow in mul [unsafe_s]"); return false; }
        if ((flags & PIR_FLAG_UNSAFE_U) && ovf_u) { pir_interp_fail(it, PIR_INTERP_UB, "unsigned_overflow in mul [unsafe_u]"); return false; }
        *out = res;
        return true;
    }
    if (op == PIR_OP_DIV_S || op == PIR_OP_REM_S) {
        if (sb == 0) {
            pir_interp_fail(it, (flags & PIR_FLAG_UNSAFE) ? PIR_INTERP_UB : PIR_INTERP_TRAP,
                            "signed division by zero");
            return false;
        }
        if (sa == smin_bits(bits) && sb == -1) {
            if (flags & PIR_FLAG_WRAP) {
                *out = (op == PIR_OP_DIV_S) ? ((uint64_t)smin_bits(bits) & mask) : 0u;
                return true;
            }
            pir_interp_fail(it, (flags & PIR_FLAG_UNSAFE) ? PIR_INTERP_UB : PIR_INTERP_TRAP,
                            "signed division overflow (INT_MIN / -1)");
            return false;
        }
        *out = (uint64_t)(op == PIR_OP_DIV_S ? (sa / sb) : (sa % sb)) & mask;
        return true;
    }
    if (op == PIR_OP_DIV_U || op == PIR_OP_REM_U) {
        if (ub == 0u) {
            pir_interp_fail(it, (flags & PIR_FLAG_UNSAFE) ? PIR_INTERP_UB : PIR_INTERP_TRAP,
                            "unsigned division by zero");
            return false;
        }
        *out = (op == PIR_OP_DIV_U ? (ua / ub) : (ua % ub)) & mask;
        return true;
    }
    if (op == PIR_OP_AND) { *out = (ua & ub) & mask; return true; }
    if (op == PIR_OP_OR)  { *out = (ua | ub) & mask; return true; }
    if (op == PIR_OP_XOR) { *out = (ua ^ ub) & mask; return true; }
    if (op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR) {
        if (ub >= bits) {
            if (flags & PIR_FLAG_TRAP) {
                pir_interp_fail(it, PIR_INTERP_TRAP, "shift amount %" PRIu64 " >= %u", ub, bits);
                return false;
            }
            if (flags & PIR_FLAG_UNSAFE) {
                pir_interp_fail(it, PIR_INTERP_UB, "shift amount %" PRIu64 " >= %u [unsafe]", ub, bits);
                return false;
            }
            ub &= (uint64_t)(bits - 1u);
        }
        unsigned sh = (unsigned)ub;
        if (op == PIR_OP_SHL) {
            *out = (ua << sh) & mask;
        } else if (op == PIR_OP_SHR) {
            *out = (ua >> sh) & mask;
        } else {
            uint64_t shifted = ua >> sh;
            if (sh > 0u && (ua & ((uint64_t)1u << (bits - 1u))) != 0u) {
                shifted |= (mask << (bits - sh)) & mask;
            }
            *out = shifted & mask;
        }
        return true;
    }
    return false;
}

static bool eval_fpto_int_lane(PirInterp *it, PirOpcode op, uint32_t flags,
                               unsigned dst_bits, double d, uint64_t *out) {
    bool is_signed = (op == PIR_OP_FPTOSI);
    double lo_lim = is_signed ? -(double)((uint64_t)1u << (dst_bits - 1u)) : 0.0;
    double hi_lim = is_signed ?  (double)((uint64_t)1u << (dst_bits - 1u))
                              : (dst_bits == 64u ? 18446744073709551616.0
                                                 : (double)((uint64_t)1u << dst_bits));
    double td = trunc(d);
    bool bad = isnan(d) || isinf(d) || td < lo_lim || td >= hi_lim;
    if (bad) {
        if (flags & PIR_FLAG_TRAP) {
            pir_interp_fail(it, PIR_INTERP_TRAP, "float-to-int out of range or NaN");
            return false;
        }
        if (flags & PIR_FLAG_UNSAFE) {
            pir_interp_fail(it, PIR_INTERP_UB, "float-to-int out of range or NaN [unsafe]");
            return false;
        }
        /* Default (flagless): saturate */
        if (isnan(d))       { *out = 0u; return true; }
        if (d < lo_lim)     { *out = is_signed ? ((uint64_t)smin_bits(dst_bits) & width_mask(dst_bits)) : 0u; return true; }
        *out = is_signed ? (uint64_t)smax_bits(dst_bits) : width_mask(dst_bits);
        return true;
    }
    if (is_signed) {
        *out = (uint64_t)(int64_t)d & width_mask(dst_bits);
    } else {
        *out = (uint64_t)d & width_mask(dst_bits);
    }
    return true;
}

static bool eval_fcmp_lane(PirOpcode op, double a, double b) {
    bool un = isnan(a) || isnan(b);
    if (op == PIR_OP_FCMP_OEQ) return !un && a == b;
    if (op == PIR_OP_FCMP_ONE) return !un && a != b;
    if (op == PIR_OP_FCMP_OLT) return !un && a <  b;
    if (op == PIR_OP_FCMP_OLE) return !un && a <= b;
    if (op == PIR_OP_FCMP_OGT) return !un && a >  b;
    if (op == PIR_OP_FCMP_OGE) return !un && a >= b;
    if (op == PIR_OP_FCMP_UEQ) return  un || a == b;
    if (op == PIR_OP_FCMP_UNE) return  un || a != b;
    if (op == PIR_OP_FCMP_ULT) return  un || a <  b;
    if (op == PIR_OP_FCMP_ULE) return  un || a <= b;
    if (op == PIR_OP_FCMP_UGT) return  un || a >  b;
    if (op == PIR_OP_FCMP_UGE) return  un || a >= b;
    return false;
}

/* =========================================================================
 * Operand Evaluation & Function Execution
 * ========================================================================= */

typedef struct {
    uint32_t token_id;
    uint32_t dyn_mark;
} StackSaveMark;

typedef struct {
    bool       has_out;
    PirPtr     out;
    PirPtr     jb;
    PirBlockId blk;
    uint32_t   j;
    PirValueId res;
    PirValueId res1;
} SetjmpCheckpoint;

typedef struct PirInterpCallFrame {
    const PirFunction      *fn;
    uint32_t                frame_id;
    PirVal                 *vals;
    uint32_t               *static_allocas;
    PIR_VEC(uint32_t)       stack_allocs;
    PIR_VEC(uint32_t)       dyn_stack_allocs;
    PIR_VEC(StackSaveMark)  active_saves;
    uint32_t                next_save_id;
    const PirVal           *varargs;
    const PirCallArgMeta   *vararg_meta;
    uint32_t                vararg_count;
    PIR_VEC(SetjmpCheckpoint) setjmps;
    uint32_t                active_lpad_id;
    struct PirInterpCallFrame *prev_frame;
} CallFrame;

uint32_t pir_interp_find_table_lpad(const PirInterp *it, PirPtr jb_slot) {
    for (const CallFrame *f = it->cur_frame; f != NULL; f = f->prev_frame) {
        for (uint32_t s = 0u; s < f->setjmps.len; ++s) {
            if (f->setjmps.data[s].jb.alloc_id == jb_slot.alloc_id &&
                f->setjmps.data[s].jb.offset   == jb_slot.offset) {
                return f->active_lpad_id;
            }
        }
    }
    return 0u;
}

static PirVal eval_operand(PirInterp *it, const CallFrame *fr, const PirOperand *op) {
    PirVal v;
    memset(&v, 0, sizeof(v));
    v.ty = op->type;
    switch (op->kind) {
        case PIR_OPER_VAL:
            return fr->vals[op->u.val];
        case PIR_OPER_IMM_INT: {
            uint64_t x = op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo)
                                                   : op->u.imm_int.lo;
            if (op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_PTR) {
                v.ptr = pir_interp_int_to_ptr(it, x);
            } else {
                pir_val_set_u64(&v, op->type, x);
            }
            return v;
        }
        case PIR_OPER_IMM_FLOAT: {
            uint64_t fb = (op->type.kind == PIR_TYPE_SCALAR &&
                           op->type.u.scalar == PIR_SCALAR_F32 &&
                           op->u.imm_float.has_f32_bits)
                          ? (uint64_t)op->u.imm_float.f32_bits
                          : op->u.imm_float.bits;
            pir_val_set_u64(&v, op->type, fb);
            return v;
        }
        case PIR_OPER_SYM: {
            const PirModule *mod = it->mod;
            int64_t sym_off = pir_trunc_ptr_offset(op->u.sym.offset, (uint32_t)it->ptr_bytes);
            if (op->u.sym.id != PIR_INVALID_ID) {
                if (op->u.sym.is_func && op->u.sym.id < mod->funcs.len &&
                    strcmp(mod->funcs.data[op->u.sym.id].name, op->u.sym.name) == 0) {
                    v.ptr.alloc_id = it->func_allocs[op->u.sym.id];
                    v.ptr.offset   = sym_off;
                    return v;
                }
                if (!op->u.sym.is_func && op->u.sym.id < mod->globals.len &&
                    strcmp(mod->globals.data[op->u.sym.id].name, op->u.sym.name) == 0) {
                    v.ptr.alloc_id = it->global_allocs[op->u.sym.id];
                    v.ptr.offset   = sym_off;
                    return v;
                }
            }
            const char *sname = op->u.sym.name;
            for (uint32_t a = 0u; a < mod->aliases.len; ++a) {
                if (strcmp(mod->aliases.data[a].name, sname) == 0) {
                    sname = mod->aliases.data[a].target;
                    break;
                }
            }
            for (uint32_t i = 0u; i < mod->globals.len; ++i) {
                if (strcmp(mod->globals.data[i].name, sname) == 0) {
                    v.ptr.alloc_id = it->global_allocs[i];
                    v.ptr.offset   = sym_off;
                    return v;
                }
            }
            for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
                if (strcmp(mod->funcs.data[i].name, sname) == 0) {
                    v.ptr.alloc_id = it->func_allocs[i];
                    v.ptr.offset   = sym_off;
                    return v;
                }
            }
            pir_interp_fail(it, PIR_INTERP_ERR, "unresolved symbol '@%s'", op->u.sym.name);
            return v;
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            pir_interp_fail(it, PIR_INTERP_ERR, "HIR invoke placeholder in LIR interpreter");
            return v;
        case PIR_OPER_UNDEF:
            /* Deterministic zero-bit value of expected type. */
            return v;
    }
    return v;
}

static bool check_bool_i8(PirInterp *it, const PirVal *v, uint8_t *out) {
    if (!interp_require_init(it, v)) return false;
    uint64_t x = pir_val_get_u64(v);
    if (x != 0u && x != 1u) {
        pir_interp_fail(it, PIR_INTERP_UB, "invalid boolean i8 value %" PRIu64 " (must be 0 or 1)", x);
        return false;
    }
    *out = (uint8_t)x;
    return true;
}

static bool exec_function(PirInterp *it, PirFuncId func_id,
                          const PirVal *args, const PirCallArgMeta *arg_meta,
                          uint32_t arg_count, PirVal *out_rets, uint32_t out_ret_cap);

static bool exec_call_target(PirInterp *it, PirFuncId cid, PirSigId sig_id,
                             const PirVal *args, const PirCallArgMeta *arg_meta,
                             uint32_t arg_count, PirVal *out_rets, uint32_t out_ret_cap) {
    const PirFunction *callee = &it->mod->funcs.data[cid];
    if (callee->naked_asm != NULL) {
        pir_interp_fail(it, PIR_INTERP_ERR, "cannot interpret naked assembly function '@%s'", callee->name);
        return false;
    }
    if (callee->is_defined) {
        return exec_function(it, cid, args, arg_meta, arg_count, out_rets, out_ret_cap);
    }
    for (uint32_t k = 0u; k < arg_count; ++k) {
        if (!interp_require_init(it, &args[k])) return false;
    }
    PirType ret_ty = (sig_id < it->mod->sigs.len)
                     ? it->mod->sigs.data[sig_id].ret_type
                     : callee->ret_type;
    uint32_t callee_rc = (sig_id < it->mod->sigs.len)
                         ? pir_sig_ret_count(&it->mod->sigs.data[sig_id])
                         : pir_fn_ret_count(callee);
    uint32_t shim_rc = (callee_rc < out_ret_cap) ? callee_rc : out_ret_cap;
    const char *sname = pir_sym_is_raw(callee->name) ? callee->name + 1 : callee->name;
    if (pir_interp_try_shim(it, sname, args, arg_count, ret_ty, out_rets, shim_rc)) {
        return it->status == PIR_INTERP_OK;
    }
    pir_interp_fail(it, PIR_INTERP_ERR, "unimplemented extern function '@%s'", callee->name);
    return false;
}

static void transfer_branch(PirInterp *it, CallFrame *fr, const PirBranchTarget *bt,
                            PirBlockId *cur_blk) {
    const PirBlock *dst = &fr->fn->blocks.data[bt->target];
    if (bt->arg_count > 0u) {
        PirVal stack_tmp[16];
        PirVal *tmp = (bt->arg_count <= 16u)
                      ? stack_tmp
                      : (PirVal *)malloc(bt->arg_count * sizeof(PirVal));
        if (!tmp) abort();
        for (uint32_t k = 0u; k < bt->arg_count; ++k) {
            tmp[k] = eval_operand(it, fr, &bt->args[k]);
        }
        for (uint32_t k = 0u; k < bt->arg_count; ++k) {
            fr->vals[dst->params.data[k]] = tmp[k];
        }
        if (tmp != stack_tmp) free(tmp);
    }
    *cur_blk = bt->target;
}

static bool interp_resolve_indirect_callee(PirInterp *it, CallFrame *fr, const PirInst *inst,
                                           const char *op_name, PirFuncId *out_cid) {
    PirVal fn_ptr = eval_operand(it, fr, &inst->operands[0]);
    if (!interp_require_init(it, &fn_ptr)) return false;
    if (fn_ptr.ptr.alloc_id == 0u || fn_ptr.ptr.alloc_id >= it->allocs.len ||
        !it->allocs.data[fn_ptr.ptr.alloc_id].is_func || fn_ptr.ptr.offset != 0) {
        pir_interp_fail(it, PIR_INTERP_UB, "%s through non-function pointer", op_name);
        return false;
    }
    PirFuncId cid = it->allocs.data[fn_ptr.ptr.alloc_id].func_id;
    const PirFunction *callee = &it->mod->funcs.data[cid];
    const PirSigDef *sig = (inst->sig_id < it->mod->sigs.len)
                           ? &it->mod->sigs.data[inst->sig_id] : NULL;
    uint32_t nargs = inst->operand_count - 1u;
    if ((!callee->is_variadic && nargs != callee->param_count) ||
        (callee->is_variadic && nargs < callee->param_count)) {
        pir_interp_fail(it, PIR_INTERP_UB,
                        "%s argument count mismatch for '@%s' (expected %s%u, got %u)",
                        op_name, callee->name, callee->is_variadic ? "at least " : "",
                        callee->param_count, nargs);
        return false;
    }
    if (sig) {
        uint32_t src_n = pir_sig_ret_count(sig);
        uint32_t crc_n = pir_fn_ret_count(callee);
        bool ret_ok = (src_n == crc_n);
        for (uint32_t mr = 0u; ret_ok && mr < src_n; ++mr) {
            if (!pir_type_eq(pir_sig_ret_type(sig, mr), pir_fn_ret_type(callee, mr))) {
                ret_ok = false;
            }
        }
        if (sig->cc != callee->cc ||
            sig->is_variadic != callee->is_variadic ||
            !ret_ok ||
            sig->cabi_ret.kind != callee->cabi_ret.kind ||
            sig->param_count != callee->param_count) {
            pir_interp_fail(it, PIR_INTERP_UB,
                            "%s signature mismatch for '@%s'", op_name, callee->name);
            return false;
        }
        for (uint32_t k = 0u; k < callee->param_count; ++k) {
            if (!pir_type_eq(sig->params[k].type, callee->params[k].type) ||
                sig->params[k].abi_byval_size != callee->params[k].abi_byval_size ||
                sig->params[k].abi_force_stack != callee->params[k].abi_force_stack) {
                pir_interp_fail(it, PIR_INTERP_UB,
                                "%s parameter type mismatch for '@%s'", op_name, callee->name);
                return false;
            }
        }
    }
    *out_cid = cid;
    return true;
}

static void interp_exec_va_start(PirInterp *it, CallFrame *fr, const PirFunction *fn,
                                 const PirInst *inst) {
    PirVal ap = eval_operand(it, fr, &inst->operands[0]);
    if (!interp_require_init(it, &ap)) return;
    bool is_sysv_x64 = (it->target && it->target->arch == PIR_ARCH_X86_64 &&
                        !pir_os_is_win_abi(it->target->os));
    bool is_aapcs64_lin = (it->target && it->target->arch == PIR_ARCH_ARM64 &&
                           it->target->os != PIR_OS_MACOS &&
                           !pir_os_is_win_abi(it->target->os));
    bool is_darwin_arm64 = (it->target && it->target->arch == PIR_ARCH_ARM64 &&
                            it->target->os == PIR_OS_MACOS);
    bool is_sysv_ppc32   = (it->target && it->target->arch == PIR_ARCH_PPC32);
    bool is_s390x        = (it->target && it->target->arch == PIR_ARCH_S390X);

    if (is_sysv_x64) {
        uint32_t gp_used = 0u, fp_used = 0u;
        for (uint32_t k = 0u; k < fn->param_count; ++k) {
            if (fn->params[k].abi_byval_size > 0u || fn->params[k].abi_force_stack) continue;
            PirType pt = fn->params[k].type;
            if (pir_type_is_float(pt) || pt.kind == PIR_TYPE_VECTOR) {
                if (fp_used < 8u) fp_used++;
            } else {
                if (gp_used < 6u) gp_used++;
            }
        }
        uint32_t init_gp_off = gp_used * 8u;
        uint32_t init_fp_off = 48u + fp_used * 16u;
        uint32_t rsa_aid = pir_interp_alloc_new(it, 176u, 16u, false, false, true);
        size_t oaa_cap = 64u;
        uint32_t oaa_align = 32u;
        for (uint32_t k = 0u; k < fr->vararg_count; ++k) {
            const PirCallArgMeta *mt = fr->vararg_meta ? &fr->vararg_meta[k] : NULL;
            uint32_t arg_al = 8u;
            if (mt && mt->byval_align > arg_al) arg_al = mt->byval_align;
            if (mt && mt->stack_align > arg_al) arg_al = mt->stack_align;
            if (arg_al > oaa_align && pir_is_pow2_u32(arg_al) && arg_al <= (1u << 16)) {
                oaa_align = arg_al;
            }
            size_t base_sz = (mt && mt->byval_size > 0u) ? (size_t)mt->byval_size : 64u;
            oaa_cap += base_sz + (size_t)arg_al + 64u;
        }
        uint32_t oaa_aid = pir_interp_alloc_new(it, oaa_cap, oaa_align, false, false, true);
        if (rsa_aid == 0u || oaa_aid == 0u) return;
        PIR_VEC_PUSH(&fr->stack_allocs, rsa_aid);
        PIR_VEC_PUSH(&fr->stack_allocs, oaa_aid);

        uint64_t oaa_base_va = it->allocs.data[oaa_aid].base_addr;
        uint32_t gp_off = init_gp_off;
        uint32_t fp_off = init_fp_off;
        size_t oaa_off = 0u;
        for (uint32_t k = 0u; k < fr->vararg_count; ++k) {
            const PirVal *va = &fr->varargs[k];
            const PirCallArgMeta *mt = fr->vararg_meta ? &fr->vararg_meta[k] : NULL;
            if (mt && mt->byval_size > 0u) {
                if (!interp_require_init(it, va)) return;
                size_t al = (mt->byval_align > 8u) ? (size_t)mt->byval_align : 8u;
                uint64_t cur_va = oaa_base_va + (uint64_t)oaa_off;
                uint64_t al_va  = (cur_va + (uint64_t)al - 1u) & ~((uint64_t)al - 1u);
                oaa_off = (size_t)(al_va - oaa_base_va);
                PirPtr dst = { oaa_aid, (int64_t)oaa_off };
                pir_interp_mem_copy(it, dst, va->ptr, (size_t)mt->byval_size, false);
                oaa_off += ((size_t)mt->byval_size + 7u) & ~(size_t)7u;
                continue;
            }
            bool is_fp = (pir_type_is_float(va->ty) || va->ty.kind == PIR_TYPE_VECTOR);
            size_t vsz = type_byte_size(va->ty, it->ptr_bytes);
            if (vsz == 0u) vsz = 8u;
            if (is_fp) {
                uint32_t rstep = (vsz > 16u) ? (uint32_t)((vsz + 15u) & ~(size_t)15u) : 16u;
                PirPtr dst;
                if (!(mt && mt->force_stack) && fp_off + rstep <= 176u) {
                    dst.alloc_id = rsa_aid;
                    dst.offset   = (int64_t)fp_off;
                    fp_off += rstep;
                } else {
                    size_t al = (vsz > 8u) ? ((vsz > 32u) ? 32u : vsz) : 8u;
                    if (mt && mt->stack_align > al) al = mt->stack_align;
                    uint64_t cur_va = oaa_base_va + (uint64_t)oaa_off;
                    uint64_t al_va  = (cur_va + (uint64_t)al - 1u) & ~((uint64_t)al - 1u);
                    oaa_off = (size_t)(al_va - oaa_base_va);
                    dst.alloc_id = oaa_aid;
                    dst.offset   = (int64_t)oaa_off;
                    oaa_off += (vsz + 7u) & ~(size_t)7u;
                }
                interp_mem_write_val(it, dst, va, vsz, 1u, false);
            } else {
                PirPtr dst;
                if (!(mt && mt->force_stack) && gp_off + 8u <= 48u) {
                    dst.alloc_id = rsa_aid;
                    dst.offset   = (int64_t)gp_off;
                    gp_off += 8u;
                } else {
                    size_t al = (mt && mt->stack_align > 8u) ? (size_t)mt->stack_align : 8u;
                    uint64_t cur_va = oaa_base_va + (uint64_t)oaa_off;
                    uint64_t al_va  = (cur_va + (uint64_t)al - 1u) & ~((uint64_t)al - 1u);
                    oaa_off = (size_t)(al_va - oaa_base_va);
                    dst.alloc_id = oaa_aid;
                    dst.offset   = (int64_t)oaa_off;
                    oaa_off += 8u;
                }
                if (va->ty.kind == PIR_TYPE_SCALAR && va->ty.u.scalar == PIR_SCALAR_PTR) {
                    interp_mem_write_ptr_val(it, dst, va, 1u);
                } else {
                    interp_mem_write_val(it, dst, va, vsz <= 8u ? vsz : 8u, 1u, false);
                }
            }
        }
        PirPtr p0 = ap.ptr, p4, p8, p16;
        if (!pir_ptr_offset_checked(it, ap.ptr, 4, &p4) ||
            !pir_ptr_offset_checked(it, ap.ptr, 8, &p8) ||
            !pir_ptr_offset_checked(it, ap.ptr, 16, &p16)) return;
        PirPtr oaa_ptr = { oaa_aid, 0 };
        PirPtr rsa_ptr = { rsa_aid, 0 };
        pir_interp_mem_write(it, p0, &init_gp_off, 4u, 1u);
        pir_interp_mem_write(it, p4, &init_fp_off, 4u, 1u);
        pir_interp_mem_write_ptr(it, p8, oaa_ptr, 1u);
        pir_interp_mem_write_ptr(it, p16, rsa_ptr, 1u);
    } else if (is_aapcs64_lin) {
        uint32_t gp_used = 0u, fp_used = 0u;
        for (uint32_t k = 0u; k < fn->param_count; ++k) {
            if (k == 0u && fn->cabi_ret.kind == PIR_CABI_RET_SRET_X8) continue;
            if (fn->params[k].abi_force_stack) continue;
            PirType pt = fn->params[k].type;
            if (pir_type_is_float(pt) || pt.kind == PIR_TYPE_VECTOR) {
                if (fp_used < 8u) fp_used++;
            } else {
                if (fn->params[k].abi_stack_align >= 16u && (gp_used & 1u) != 0u && gp_used < 8u) {
                    gp_used++;
                }
                if (gp_used < 8u) gp_used++;
            }
        }
        int32_t init_gr = -(int32_t)((8u - gp_used) * 8u);
        int32_t init_vr = -(int32_t)((8u - fp_used) * 16u);
        uint32_t gr_aid = pir_interp_alloc_new(it, 64u, 16u, false, false, true);
        uint32_t vr_aid = pir_interp_alloc_new(it, 128u, 16u, false, false, true);
        size_t stk_cap = 32u + (size_t)fr->vararg_count * 64u;
        uint32_t stk_aid = pir_interp_alloc_new(it, stk_cap, 16u, false, false, true);
        if (gr_aid == 0u || vr_aid == 0u || stk_aid == 0u) return;
        PIR_VEC_PUSH(&fr->stack_allocs, gr_aid);
        PIR_VEC_PUSH(&fr->stack_allocs, vr_aid);
        PIR_VEC_PUSH(&fr->stack_allocs, stk_aid);

        int32_t cur_gr = init_gr;
        int32_t cur_vr = init_vr;
        size_t stk_off = 0u;
        for (uint32_t k = 0u; k < fr->vararg_count; ++k) {
            const PirVal *va = &fr->varargs[k];
            const PirCallArgMeta *mt = fr->vararg_meta ? &fr->vararg_meta[k] : NULL;
            bool force_stk = (mt && mt->force_stack);
            bool is_fp = (pir_type_is_float(va->ty) || va->ty.kind == PIR_TYPE_VECTOR);
            size_t vsz = type_byte_size(va->ty, it->ptr_bytes);
            if (vsz == 0u) vsz = 8u;
            if (is_fp) {
                int32_t rstep = (vsz > 16u) ? (int32_t)((vsz + 15u) & ~(size_t)15u) : 16;
                PirPtr dst;
                if (!force_stk && cur_vr + rstep <= 0) {
                    dst.alloc_id = vr_aid;
                    dst.offset   = (int64_t)(128 + cur_vr);
                    cur_vr += rstep;
                } else {
                    if (!force_stk) cur_vr = 0;
                    size_t al = (vsz > 8u) ? 16u : 8u;
                    if (mt && mt->stack_align > al) al = mt->stack_align;
                    stk_off = (stk_off + al - 1u) & ~(al - 1u);
                    dst.alloc_id = stk_aid;
                    dst.offset   = (int64_t)stk_off;
                    stk_off += (vsz + 7u) & ~(size_t)7u;
                }
                interp_mem_write_val(it, dst, va, vsz, 1u, false);
            } else {
                size_t slot_sz = (vsz > 8u) ? ((vsz + 7u) & ~(size_t)7u) : 8u;
                uint32_t gr_off = (uint32_t)(64 + cur_gr);
                if (!force_stk && mt && mt->stack_align >= 16u) {
                    gr_off = (gr_off + 15u) & ~15u;
                }
                PirPtr dst;
                if (!force_stk && gr_off + slot_sz <= 64u) {
                    dst.alloc_id = gr_aid;
                    dst.offset   = (int64_t)gr_off;
                    cur_gr       = (int32_t)(gr_off + slot_sz) - 64;
                } else {
                    if (!force_stk) cur_gr = 0;
                    size_t al = (mt && mt->stack_align > 8u) ? (size_t)mt->stack_align : 8u;
                    stk_off = (stk_off + al - 1u) & ~(al - 1u);
                    dst.alloc_id = stk_aid;
                    dst.offset   = (int64_t)stk_off;
                    stk_off += slot_sz;
                }
                if (va->ty.kind == PIR_TYPE_SCALAR && va->ty.u.scalar == PIR_SCALAR_PTR) {
                    interp_mem_write_ptr_val(it, dst, va, 1u);
                } else {
                    interp_mem_write_val(it, dst, va, vsz, 1u, false);
                }
            }
        }
        PirPtr p0 = ap.ptr, p8, p16, p24, p28;
        if (!pir_ptr_offset_checked(it, ap.ptr, 8, &p8) ||
            !pir_ptr_offset_checked(it, ap.ptr, 16, &p16) ||
            !pir_ptr_offset_checked(it, ap.ptr, 24, &p24) ||
            !pir_ptr_offset_checked(it, ap.ptr, 28, &p28)) return;
        PirPtr stk_ptr = { stk_aid, 0 };
        PirPtr gr_top  = { gr_aid, 64 };
        PirPtr vr_top  = { vr_aid, 128 };
        pir_interp_mem_write_ptr(it, p0, stk_ptr, 1u);
        pir_interp_mem_write_ptr(it, p8, gr_top, 1u);
        pir_interp_mem_write_ptr(it, p16, vr_top, 1u);
        pir_interp_mem_write(it, p24, &init_gr, 4u, 1u);
        pir_interp_mem_write(it, p28, &init_vr, 4u, 1u);
    } else if (is_sysv_ppc32) {
        uint32_t gp_used = 0u, fp_used = 0u;
        for (uint32_t k = 0u; k < fn->param_count; ++k) {
            if (fn->params[k].abi_force_stack) {
                if (!pir_type_is_float(fn->params[k].type)) gp_used = 8u;
                continue;
            }
            PirType pt = fn->params[k].type;
            if (pir_type_is_float(pt)) {
                if (fp_used < 8u) fp_used++;
            } else {
                if (fn->params[k].abi_stack_align >= 8u && (gp_used & 1u) != 0u && gp_used < 8u) {
                    gp_used++;
                }
                if (gp_used < 8u) gp_used++;
            }
        }
        uint8_t init_gp = (uint8_t)gp_used;
        uint8_t init_fp = (uint8_t)fp_used;
        uint32_t rsa_aid = pir_interp_alloc_new(it, 96u, 8u, false, false, true);
        size_t oaa_cap = 64u + (size_t)fr->vararg_count * 16u;
        uint32_t oaa_aid = pir_interp_alloc_new(it, oaa_cap, 8u, false, false, true);
        if (rsa_aid == 0u || oaa_aid == 0u) return;
        PIR_VEC_PUSH(&fr->stack_allocs, rsa_aid);
        PIR_VEC_PUSH(&fr->stack_allocs, oaa_aid);

        uint32_t cur_gp = gp_used;
        uint32_t cur_fp = fp_used;
        size_t oaa_off = 0u;
        for (uint32_t k = 0u; k < fr->vararg_count; ++k) {
            const PirVal *va = &fr->varargs[k];
            bool is_fp  = pir_type_is_float(va->ty);
            if (is_fp) {
                PirPtr dst;
                if (cur_fp < 8u) {
                    dst.alloc_id = rsa_aid;
                    dst.offset   = (int64_t)(32u + cur_fp * 8u);
                    cur_fp++;
                } else {
                    oaa_off = (oaa_off + 7u) & ~(size_t)7u;
                    dst.alloc_id = oaa_aid;
                    dst.offset   = (int64_t)oaa_off;
                    oaa_off += 8u;
                }
                uint8_t tmp[8];
                uint8_t init_arr[8];
                memcpy(tmp, va->bytes, 8u);
                unpack_init_arr(va->uninit_mask, init_arr, 8u);
                bswap_inplace(tmp, 8u);
                bswap_inplace(init_arr, 8u);
                interp_mem_write_with_init(it, dst, tmp, init_arr, 8u, 1u);
            } else {
                const PirCallArgMeta *mt = fr->vararg_meta ? &fr->vararg_meta[k] : NULL;
                bool need_align8 = (mt && mt->stack_align >= 8u);
                PirPtr dst;
                if (need_align8) {
                    /* Split 64-bit integer: aligns cur_gp to even; if >= 7, both halves go to oaa */
                    if ((cur_gp & 1u) != 0u && cur_gp < 8u) cur_gp++;
                    if (cur_gp + 2u <= 8u) {
                        dst.alloc_id = rsa_aid;
                        dst.offset   = (int64_t)(cur_gp * 4u);
                        cur_gp++;
                    } else {
                        cur_gp = 8u;
                        oaa_off = (oaa_off + 7u) & ~(size_t)7u;
                        dst.alloc_id = oaa_aid;
                        dst.offset   = (int64_t)oaa_off;
                        oaa_off += 4u;
                    }
                } else if (cur_gp < 8u) {
                    dst.alloc_id = rsa_aid;
                    dst.offset   = (int64_t)(cur_gp * 4u);
                    cur_gp++;
                } else {
                    dst.alloc_id = oaa_aid;
                    dst.offset   = (int64_t)oaa_off;
                    oaa_off += 4u;
                }
                if (va->ty.kind == PIR_TYPE_SCALAR && va->ty.u.scalar == PIR_SCALAR_PTR) {
                    interp_mem_write_ptr_val(it, dst, va, 1u);
                } else {
                    uint32_t w32 = (uint32_t)pir_val_get_u64(va);
                    uint8_t tmp[4];
                    uint8_t init_arr[4];
                    size_t vsz = type_byte_size(va->ty, it->ptr_bytes);
                    memset(init_arr, 1, sizeof(init_arr));
                    unpack_init_arr(va->uninit_mask, init_arr, vsz < 4u ? vsz : 4u);
                    memcpy(tmp, &w32, 4u);
                    bswap_inplace(tmp, 4u);
                    bswap_inplace(init_arr, 4u);
                    interp_mem_write_with_init(it, dst, tmp, init_arr, 4u, 1u);
                }
            }
        }
        PirPtr p0 = ap.ptr, p1, p2, p4, p8;
        if (!pir_ptr_offset_checked(it, ap.ptr, 1, &p1) ||
            !pir_ptr_offset_checked(it, ap.ptr, 2, &p2) ||
            !pir_ptr_offset_checked(it, ap.ptr, 4, &p4) ||
            !pir_ptr_offset_checked(it, ap.ptr, 8, &p8)) return;
        uint16_t z16 = 0u;
        PirPtr oaa_ptr = { oaa_aid, 0 };
        PirPtr rsa_ptr = { rsa_aid, 0 };
        pir_interp_mem_write(it, p0, &init_gp, 1u, 1u);
        pir_interp_mem_write(it, p1, &init_fp, 1u, 1u);
        pir_interp_mem_write(it, p2, &z16, 2u, 1u);
        pir_interp_mem_write_ptr(it, p4, oaa_ptr, 1u);
        pir_interp_mem_write_ptr(it, p8, rsa_ptr, 1u);
    } else if (is_s390x) {
        uint64_t gp_used = 0u, fp_used = 0u;
        for (uint32_t k = 0u; k < fn->param_count; ++k) {
            PirType pt = fn->params[k].type;
            if (pt.kind == PIR_TYPE_VECTOR && it->target && it->target->caps.max_simd_bits > 0u) {
                /* SystemZ z13 Vector ABI: fixed vector args pass in %v24..%v31, not GP/FP regs. */
                continue;
            }
            if (pir_type_is_float(pt)) {
                if (fp_used < 4u) fp_used++;
            } else {
                if (gp_used < 5u) gp_used++;
            }
        }
        uint32_t rsa_aid = pir_interp_alloc_new(it, 160u, 8u, false, false, true);
        size_t oaa_cap = 64u + (size_t)fr->vararg_count * 32u;
        uint32_t oaa_aid = pir_interp_alloc_new(it, oaa_cap, 8u, false, false, true);
        if (rsa_aid == 0u || oaa_aid == 0u) return;
        PIR_VEC_PUSH(&fr->stack_allocs, rsa_aid);
        PIR_VEC_PUSH(&fr->stack_allocs, oaa_aid);

        uint64_t cur_gp = gp_used;
        uint64_t cur_fp = fp_used;
        size_t oaa_off = 0u;
        for (uint32_t k = 0u; k < fr->vararg_count; ++k) {
            const PirVal *va = &fr->varargs[k];
            if (va->ty.kind == PIR_TYPE_VECTOR && it->target && it->target->caps.max_simd_bits > 0u) {
                size_t vsz = (size_t)(pir_vec_bits(va->ty.u.vec) / 8u);
                if (vsz == 0u || vsz > 64u) vsz = 8u;
                PirPtr dst = { oaa_aid, (int64_t)oaa_off };
                interp_mem_write_val(it, dst, va, vsz, 1u, true);
                oaa_off += (vsz + 7u) & ~(size_t)7u;
                continue;
            }
            bool is_fp  = pir_type_is_float(va->ty);
            if (is_fp) {
                PirPtr dst;
                bool in_rsa = (cur_fp < 4u);
                if (in_rsa) {
                    dst.alloc_id = rsa_aid;
                    dst.offset   = (int64_t)(128u + cur_fp * 8u);
                    cur_fp++;
                } else {
                    dst.alloc_id = oaa_aid;
                    dst.offset   = (int64_t)oaa_off;
                    oaa_off += 8u;
                }
                uint8_t tmp[8];
                uint8_t init_arr[8];
                memset(tmp, 0, sizeof(tmp));
                memset(init_arr, 1, sizeof(init_arr));
                if (va->ty.kind == PIR_TYPE_SCALAR && va->ty.u.scalar == PIR_SCALAR_F32) {
                    /* SystemZ s390x: unpromoted 4B single-f32 struct sits at +0 in FP reg_save_area
                     * (high 32 bits of 64-bit FP reg) and right-justified at +4 in overflow stack slot. */
                    uint8_t *slot_p = in_rsa ? tmp : (tmp + 4u);
                    uint8_t *slot_i = in_rsa ? init_arr : (init_arr + 4u);
                    memcpy(slot_p, va->bytes, 4u);
                    unpack_init_arr(va->uninit_mask, slot_i, 4u);
                    bswap_inplace(slot_p, 4u);
                    bswap_inplace(slot_i, 4u);
                } else {
                    memcpy(tmp, va->bytes, 8u);
                    unpack_init_arr(va->uninit_mask, init_arr, 8u);
                    bswap_inplace(tmp, 8u);
                    bswap_inplace(init_arr, 8u);
                }
                interp_mem_write_with_init(it, dst, tmp, init_arr, 8u, 1u);
            } else {
                PirPtr dst;
                if (cur_gp < 5u) {
                    dst.alloc_id = rsa_aid;
                    dst.offset   = (int64_t)(16u + cur_gp * 8u);
                    cur_gp++;
                } else {
                    dst.alloc_id = oaa_aid;
                    dst.offset   = (int64_t)oaa_off;
                    oaa_off += 8u;
                }
                if (va->ty.kind == PIR_TYPE_SCALAR && va->ty.u.scalar == PIR_SCALAR_PTR) {
                    interp_mem_write_ptr_val(it, dst, va, 1u);
                } else {
                    uint64_t w64 = pir_val_get_u64(va);
                    uint8_t tmp[8];
                    uint8_t init_arr[8];
                    size_t vsz = type_byte_size(va->ty, it->ptr_bytes);
                    memset(init_arr, 1, sizeof(init_arr));
                    unpack_init_arr(va->uninit_mask, init_arr, vsz < 8u ? vsz : 8u);
                    memcpy(tmp, &w64, 8u);
                    bswap_inplace(tmp, 8u);
                    bswap_inplace(init_arr, 8u);
                    interp_mem_write_with_init(it, dst, tmp, init_arr, 8u, 1u);
                }
            }
        }
        PirPtr p0 = ap.ptr, p8, p16, p24;
        if (!pir_ptr_offset_checked(it, ap.ptr, 8, &p8) ||
            !pir_ptr_offset_checked(it, ap.ptr, 16, &p16) ||
            !pir_ptr_offset_checked(it, ap.ptr, 24, &p24)) return;
        uint8_t gpb[8], fpb[8];
        memcpy(gpb, &gp_used, 8u); bswap_inplace(gpb, 8u);
        memcpy(fpb, &fp_used, 8u); bswap_inplace(fpb, 8u);
        PirPtr oaa_ptr = { oaa_aid, 0 };
        PirPtr rsa_ptr = { rsa_aid, 0 };
        pir_interp_mem_write(it, p0, gpb, 8u, 1u);
        pir_interp_mem_write(it, p8, fpb, 8u, 1u);
        pir_interp_mem_write_ptr(it, p16, oaa_ptr, 1u);
        pir_interp_mem_write_ptr(it, p24, rsa_ptr, 1u);
    } else {
        size_t slot_sz = (it->ptr_bytes == 2u) ? 2u : (it->ptr_bytes == 4u) ? 4u : 8u;
        size_t cap = (it->ptr_bytes == 2u ? 8u : 32u) + (size_t)fr->vararg_count * (it->ptr_bytes == 2u ? 16u : 64u);
        for (uint32_t k = 0u; k < fr->vararg_count; ++k) {
            const PirCallArgMeta *mt = fr->vararg_meta ? &fr->vararg_meta[k] : NULL;
            if (mt && mt->byval_size > 0u) cap += (size_t)mt->byval_size + 16u;
        }
        uint32_t va_aid = pir_interp_alloc_new(it, cap, it->ptr_bytes == 2u ? 2u : 16u, false, false, true);
        if (va_aid == 0u) return;
        PIR_VEC_PUSH(&fr->stack_allocs, va_aid);
        size_t off = 0u;
        uint8_t avr_va_grp_rem = 0u;
        bool is_avr_va = (it->target && it->target->arch == PIR_ARCH_AVR);
        for (uint32_t k = 0u; k < fr->vararg_count; ++k) {
            const PirVal *va = &fr->varargs[k];
            const PirCallArgMeta *mt = fr->vararg_meta ? &fr->vararg_meta[k] : NULL;
            bool in_avr_va_agg = false;
            if (is_avr_va) {
                if (avr_va_grp_rem == 0u && mt && mt->group_words >= 1u) {
                    avr_va_grp_rem = mt->group_words;
                }
                if (avr_va_grp_rem > 0u) {
                    in_avr_va_agg = true;
                    avr_va_grp_rem--;
                }
            }
            if (mt && mt->byval_size > 0u) {
                if (!interp_require_init(it, va)) return;
                size_t al = (mt->byval_align > slot_sz) ? (size_t)mt->byval_align : slot_sz;
                if (al > slot_sz) {
                    off = (off + al - 1u) & ~(al - 1u);
                }
                PirPtr dst = { va_aid, (int64_t)off };
                pir_interp_mem_copy(it, dst, va->ptr, (size_t)mt->byval_size, false);
                off += ((size_t)mt->byval_size + slot_sz - 1u) & ~(slot_sz - 1u);
                continue;
            }
            size_t vsz = type_byte_size(va->ty, it->ptr_bytes);
            if (vsz == 0u) vsz = slot_sz;
            if (is_darwin_arm64 || (it->target && (it->target->arch == PIR_ARCH_RV64 ||
                                                   it->target->arch == PIR_ARCH_LOONGARCH64))) {
                size_t al = (vsz > 8u) ? 16u : 8u;
                if (mt && mt->stack_align > al) al = mt->stack_align;
                if (al > 8u) {
                    off = (off + al - 1u) & ~(al - 1u);
                }
            } else if (it->target && (it->target->arch == PIR_ARCH_PPC64 ||
                                      it->target->arch == PIR_ARCH_MIPS64)) {
                size_t al = (va->ty.kind == PIR_TYPE_VECTOR && vsz >= 16u) ? 16u : 8u;
                if (mt && mt->stack_align > al) al = mt->stack_align;
                if (al > 8u) {
                    off = (off + al - 1u) & ~(al - 1u);
                }
            } else if (it->target && (it->target->arch == PIR_ARCH_RV32 ||
                                      it->target->arch == PIR_ARCH_THUMB2 ||
                                      it->target->arch == PIR_ARCH_THUMB1 ||
                                      it->target->arch == PIR_ARCH_ARM32 ||
                                      it->target->arch == PIR_ARCH_MIPS32 ||
                                      it->target->arch == PIR_ARCH_XTENSA)) {
                size_t al = (vsz >= 8u) ? 8u : 4u;
                if (mt && mt->stack_align > al) al = mt->stack_align;
                if (al > 4u) {
                    off = (off + al - 1u) & ~(al - 1u);
                }
            }
            PirPtr dst = { va_aid, (int64_t)off };
            bool be_tgt = (it->target && it->target->is_big_endian);
            if (va->ty.kind == PIR_TYPE_SCALAR && va->ty.u.scalar == PIR_SCALAR_PTR) {
                interp_mem_write_ptr_val(it, dst, va, 1u);
            } else if (be_tgt && va->ty.kind == PIR_TYPE_VECTOR && vsz <= 64u) {
                interp_mem_write_val(it, dst, va, vsz, 1u, true);
            } else if (be_tgt && vsz <= 16u) {
                if (vsz < slot_sz && slot_sz <= 8u) {
                    uint64_t wv = pir_val_get_u64(va);
                    uint8_t tmp[8];
                    uint8_t init_arr[8];
                    memset(init_arr, 1, sizeof(init_arr));
                    unpack_init_arr(va->uninit_mask, init_arr, vsz);
                    memcpy(tmp, &wv, slot_sz);
                    bswap_inplace(tmp, slot_sz);
                    bswap_inplace(init_arr, slot_sz);
                    interp_mem_write_with_init(it, dst, tmp, init_arr, slot_sz, 1u);
                } else {
                    interp_mem_write_val(it, dst, va, vsz, 1u, true);
                }
            } else {
                interp_mem_write_val(it, dst, va, vsz, 1u, false);
            }
            if (in_avr_va_agg && vsz == 1u) {
                off += 1u;
            } else {
                off += (vsz + slot_sz - 1u) & ~(slot_sz - 1u);
            }
        }
        PirPtr va_ptr = { va_aid, 0 };
        pir_interp_mem_write_ptr(it, ap.ptr, va_ptr, 1u);
    }
}

static bool exec_function(PirInterp *it, PirFuncId func_id,
                          const PirVal *args, const PirCallArgMeta *arg_meta,
                          uint32_t arg_count, PirVal *out_rets, uint32_t out_ret_cap) {
    if (it->call_depth >= PIR_MAX_CALL_DEPTH) {
        pir_interp_fail(it, PIR_INTERP_UB, "interpreter stack overflow (depth > %u)", PIR_MAX_CALL_DEPTH);
        return false;
    }
    const PirFunction *fn = &it->mod->funcs.data[func_id];
    PirVal *tail_args = NULL;
    CallFrame *saved_frame = it->cur_frame;
    it->call_depth++;

tail_enter:
    (void)0;
    CallFrame fr;
    memset(&fr, 0, sizeof(fr));
    fr.fn = fn;
    fr.frame_id = ++it->next_frame_id;
    fr.prev_frame = saved_frame;
    it->cur_frame = &fr;
    fr.vals = (PirVal *)calloc(fn->values.len + 1u, sizeof(PirVal));
    fr.static_allocas = (uint32_t *)calloc(fn->insts.len + 1u, sizeof(uint32_t));
    if (!fr.vals || !fr.static_allocas) abort();
    for (uint32_t i = 0u; i < fn->param_count; ++i) {
        if (fn->params[i].val_id < fn->values.len) {
            if (i < arg_count) {
                if (fn->params[i].abi_byval_size > 0u) {
                    if (!interp_require_init(it, &args[i])) break;
                    if (fn->params[i].abi_byval_size > PIR_MAX_ALLOC_SIZE) {
                        pir_interp_fail(it, PIR_INTERP_ERR,
                                        "byval_size %" PRIu64 " exceeds interpreter limit",
                                        fn->params[i].abi_byval_size);
                        break;
                    }
                    uint32_t bval_al = fn->params[i].abi_byval_align
                                       ? fn->params[i].abi_byval_align : 8u;
                    uint32_t copy_aid = pir_interp_alloc_new(it,
                                                             (size_t)fn->params[i].abi_byval_size,
                                                             bval_al, false, false, false);
                    if (copy_aid == 0u) break;
                    PIR_VEC_PUSH(&fr.stack_allocs, copy_aid);
                    PirPtr dst_p = { copy_aid, 0 };
                    if (!pir_interp_mem_copy(it, dst_p, args[i].ptr,
                                             (size_t)fn->params[i].abi_byval_size, false)) {
                        break;
                    }
                    PirVal bv;
                    memset(&bv, 0, sizeof(bv));
                    bv.ty  = fn->params[i].type;
                    bv.ptr = dst_p;
                    fr.vals[fn->params[i].val_id] = bv;
                } else {
                    fr.vals[fn->params[i].val_id] = args[i];
                }
            } else {
                fr.vals[fn->params[i].val_id].ty = fn->params[i].type;
            }
        }
    }
    if (fn->is_variadic && arg_count > fn->param_count) {
        fr.varargs      = args + fn->param_count;
        fr.vararg_meta  = arg_meta ? (arg_meta + fn->param_count) : NULL;
        fr.vararg_count = arg_count - fn->param_count;
    }

    PirBlockId cur_blk = 0u;
    uint32_t   start_j = 0u;
    bool returned = false;
    bool do_tail  = false;
    PirFuncId tail_cid = PIR_INVALID_ID;
    PirVal   *next_tail_args = NULL;
    uint32_t  next_tail_nargs = 0u;

    while (!returned && !do_tail && it->status == PIR_INTERP_OK && !it->exited && !it->unwinding) {
        const PirBlock *blk = &fn->blocks.data[cur_blk];
        uint32_t j = start_j;
        start_j = 0u;
        for (; j < blk->insts.len && !returned && it->status == PIR_INTERP_OK && !it->exited; ++j) {
            const PirInst *inst = &fn->insts.data[blk->insts.data[j]];
            PirVal r0, r1;
            memset(&r0, 0, sizeof(r0));
            memset(&r1, 0, sizeof(r1));
            if (inst->results[0] != PIR_INVALID_ID) r0.ty = fn->values.data[inst->results[0]].type;
            if (inst->results[1] != PIR_INVALID_ID) r1.ty = fn->values.data[inst->results[1]].type;

            switch (inst->op) {
                case PIR_OP_CONST:
                case PIR_OP_COPY:
                case PIR_OP_ADDR:
                    r0 = eval_operand(it, &fr, &inst->operands[0]);
                    r0.ty = inst->ty;
                    break;

                case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
                case PIR_OP_DIV_S: case PIR_OP_DIV_U: case PIR_OP_REM_S: case PIR_OP_REM_U:
                case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR:
                case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal b = eval_operand(it, &fr, &inst->operands[1]);
                    uint32_t lanes = (inst->ty.kind == PIR_TYPE_VECTOR) ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                    PirScalarType sc = (inst->ty.kind == PIR_TYPE_VECTOR)
                                       ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar;
                    unsigned bits = pir_scalar_bits(sc, it->ptr_bytes);
                    size_t bsz = (size_t)(bits / 8u);
                    if (inst->op == PIR_OP_AND || inst->op == PIR_OP_OR) {
                        if ((a.uninit_mask != 0u || b.uninit_mask != 0u) &&
                            !interp_combine_bitwise_uninit(it, inst->op, &a, &b,
                                                           (size_t)lanes * bsz, &r0.uninit_mask)) {
                            break;
                        }
                    } else if (inst->op == PIR_OP_SHL || inst->op == PIR_OP_SHR) {
                        if (!interp_require_init(it, &b)) break;
                    } else {
                        if (!interp_require_init(it, &a) || !interp_require_init(it, &b)) break;
                    }
                    uint64_t lmask = byte_mask_u64(bsz);
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        uint64_t ua = read_lane_u64(&a, l, bits);
                        uint64_t ub = read_lane_u64(&b, l, bits);
                        uint64_t out_l = 0u;
                        if (!eval_int_binop_lane(it, inst->op, inst->flags, bits, ua, ub, &out_l)) break;
                        write_lane_u64(&r0, l, bits, out_l);
                        if ((inst->op == PIR_OP_SHL || inst->op == PIR_OP_SHR) && a.uninit_mask != 0u) {
                            size_t loff = (size_t)l * bsz;
                            uint64_t lane_um = (a.uninit_mask >> loff) & lmask;
                            if (lane_um != 0u) {
                                unsigned sh = (unsigned)(ub & (uint64_t)(bits - 1u));
                                if ((sh % 8u) != 0u) {
                                    pir_interp_fail(it, PIR_INTERP_UB, "uninitialized memory read");
                                    break;
                                }
                                unsigned k = sh / 8u;
                                uint64_t res_um = (inst->op == PIR_OP_SHL)
                                                  ? ((lane_um << k) & lmask)
                                                  : (lane_um >> k);
                                r0.uninit_mask |= (res_um << loff);
                            }
                        }
                    }
                    break;
                }

                case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
                case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
                case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal b = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &a) || !interp_require_init(it, &b)) break;
                    unsigned bits = pir_scalar_bits(inst->ty.u.scalar, it->ptr_bytes);
                    uint64_t mask = width_mask(bits);
                    uint64_t ua = pir_val_get_u64(&a) & mask;
                    uint64_t ub = pir_val_get_u64(&b) & mask;
                    int64_t sa = sext_u64(ua, bits), sb = sext_u64(ub, bits);
                    uint64_t res = 0u;
                    bool ovf = false;
                    if (inst->op == PIR_OP_ADD_OVF_S || inst->op == PIR_OP_ADD_OVF_U) {
                        res = (ua + ub) & mask;
                        ovf = (inst->op == PIR_OP_ADD_OVF_U)
                              ? ((bits == 64u) ? (res < ua) : ((ua + ub) > mask))
                              : ((sa > 0 && sb > 0 && sext_u64(res, bits) < 0) ||
                                 (sa < 0 && sb < 0 && sext_u64(res, bits) >= 0));
                    } else if (inst->op == PIR_OP_SUB_OVF_S || inst->op == PIR_OP_SUB_OVF_U) {
                        res = (ua - ub) & mask;
                        ovf = (inst->op == PIR_OP_SUB_OVF_U)
                              ? (ua < ub)
                              : ((sa >= 0 && sb < 0 && sext_u64(res, bits) < 0) ||
                                 (sa < 0 && sb > 0 && sext_u64(res, bits) >= 0));
                    } else {
                        uint64_t lo = 0u, hi = 0u;
                        if (inst->op == PIR_OP_MUL_OVF_U) {
                            mul_u64_wide(ua, ub, &lo, &hi);
                            res = lo & mask;
                            ovf = (bits == 64u) ? (hi != 0u) : (lo > mask);
                        } else {
                            mul_s64_wide(sa, sb, &lo, &hi);
                            res = lo & mask;
                            int64_t sr = sext_u64(lo, bits);
                            ovf = (bits == 64u) ? ((int64_t)hi != (sr < 0 ? -1 : 0))
                                                : ((int64_t)lo < smin_bits(bits) || (int64_t)lo > smax_bits(bits));
                        }
                    }
                    pir_val_set_u64(&r0, inst->ty, res);
                    pir_val_set_u64(&r1, pir_type_scalar(PIR_SCALAR_I8), ovf ? 1u : 0u);
                    break;
                }

                case PIR_OP_ADD_CARRY:
                case PIR_OP_SUB_BORROW: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal b = eval_operand(it, &fr, &inst->operands[1]);
                    PirVal c = eval_operand(it, &fr, &inst->operands[2]);
                    if (!interp_require_init(it, &a) || !interp_require_init(it, &b) ||
                        !interp_require_init(it, &c)) break;
                    unsigned bits = pir_scalar_bits(inst->ty.u.scalar, it->ptr_bytes);
                    uint64_t mask = width_mask(bits);
                    uint64_t ua = pir_val_get_u64(&a) & mask;
                    uint64_t ub = pir_val_get_u64(&b) & mask;
                    uint64_t ci = pir_val_get_u64(&c) & 1u;
                    uint64_t res = 0u, cout = 0u;
                    if (inst->op == PIR_OP_ADD_CARRY) {
                        if (bits == 64u) {
                            uint64_t s1 = ua + ub;
                            uint64_t c1 = (s1 < ua) ? 1u : 0u;
                            uint64_t s2 = s1 + ci;
                            uint64_t c2 = (s2 < s1) ? 1u : 0u;
                            res = s2; cout = c1 | c2;
                        } else {
                            uint64_t sum = ua + ub + ci;
                            res = sum & mask;
                            cout = (sum > mask) ? 1u : 0u;
                        }
                    } else {
                        if (bits == 64u) {
                            uint64_t b1 = (ua < ub) ? 1u : 0u;
                            uint64_t d1 = ua - ub;
                            uint64_t b2 = (d1 < ci) ? 1u : 0u;
                            res = d1 - ci; cout = b1 | b2;
                        } else {
                            res = (ua - ub - ci) & mask;
                            cout = (ua < ub + ci) ? 1u : 0u;
                        }
                    }
                    pir_val_set_u64(&r0, inst->ty, res);
                    pir_val_set_u64(&r1, pir_type_scalar(PIR_SCALAR_I8), cout);
                    break;
                }

                case PIR_OP_MUL_WIDE_U:
                case PIR_OP_MUL_WIDE_S: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal b = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &a) || !interp_require_init(it, &b)) break;
                    uint64_t lo = 0u, hi = 0u;
                    if (inst->ty.u.scalar == PIR_SCALAR_I16) {
                        if (inst->op == PIR_OP_MUL_WIDE_U) {
                            uint32_t p = (uint32_t)(uint16_t)pir_val_get_u64(&a) *
                                         (uint32_t)(uint16_t)pir_val_get_u64(&b);
                            lo = (uint16_t)p; hi = (uint16_t)(p >> 16u);
                        } else {
                            int32_t p = (int32_t)(int16_t)pir_val_get_u64(&a) *
                                        (int32_t)(int16_t)pir_val_get_u64(&b);
                            lo = (uint16_t)(uint32_t)p; hi = (uint16_t)((uint32_t)p >> 16u);
                        }
                    } else if (inst->ty.u.scalar == PIR_SCALAR_I32) {
                        if (inst->op == PIR_OP_MUL_WIDE_U) {
                            uint64_t p = (uint64_t)(uint32_t)pir_val_get_u64(&a) *
                                         (uint64_t)(uint32_t)pir_val_get_u64(&b);
                            lo = (uint32_t)p; hi = (uint32_t)(p >> 32u);
                        } else {
                            int64_t p = (int64_t)(int32_t)pir_val_get_u64(&a) *
                                        (int64_t)(int32_t)pir_val_get_u64(&b);
                            lo = (uint32_t)(uint64_t)p; hi = (uint32_t)((uint64_t)p >> 32u);
                        }
                    } else {
                        if (inst->op == PIR_OP_MUL_WIDE_U) {
                            mul_u64_wide(pir_val_get_u64(&a), pir_val_get_u64(&b), &lo, &hi);
                        } else {
                            mul_s64_wide((int64_t)pir_val_get_u64(&a), (int64_t)pir_val_get_u64(&b), &lo, &hi);
                        }
                    }
                    pir_val_set_u64(&r0, inst->ty, lo);
                    pir_val_set_u64(&r1, inst->ty, hi);
                    break;
                }

                case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
                case PIR_OP_BITREV: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &a)) break;
                    unsigned bits = pir_scalar_bits(inst->ty.u.scalar, it->ptr_bytes);
                    uint64_t ua = pir_val_get_u64(&a) & width_mask(bits);
                    uint64_t res = 0u;
                    if (inst->op == PIR_OP_CLZ || inst->op == PIR_OP_CTZ) {
                        if (ua == 0u) {
                            if (inst->flags & PIR_FLAG_NONZERO) {
                                pir_interp_fail(it, PIR_INTERP_UB, "clz/ctz [nonzero] given 0");
                                break;
                            }
                            res = bits;
                        } else if (inst->op == PIR_OP_CLZ) {
                            for (unsigned k = 0u; k < bits; ++k) {
                                if ((ua & ((uint64_t)1u << (bits - 1u - k))) != 0u) break;
                                res++;
                            }
                        } else {
                            for (unsigned k = 0u; k < bits; ++k) {
                                if ((ua & ((uint64_t)1u << k)) != 0u) break;
                                res++;
                            }
                        }
                    } else if (inst->op == PIR_OP_POPCNT) {
                        for (uint64_t t = ua; t != 0u; t &= (t - 1u)) res++;
                    } else if (inst->op == PIR_OP_BITREV) {
                        for (unsigned k = 0u; k < bits; ++k) {
                            if ((ua & ((uint64_t)1u << k)) != 0u) {
                                res |= (uint64_t)1u << (bits - 1u - k);
                            }
                        }
                    } else {
                        unsigned nbytes = bits / 8u;
                        for (unsigned k = 0u; k < nbytes; ++k) {
                            res |= ((ua >> (k * 8u)) & 0xFFu) << ((nbytes - 1u - k) * 8u);
                        }
                    }
                    pir_val_set_u64(&r0, inst->ty, res);
                    break;
                }

                case PIR_OP_ROTL: case PIR_OP_ROTR: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal b = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &a) || !interp_require_init(it, &b)) break;
                    unsigned bits = pir_scalar_bits(inst->ty.u.scalar, it->ptr_bytes);
                    uint64_t mask = width_mask(bits);
                    uint64_t ua = pir_val_get_u64(&a) & mask;
                    unsigned amt = (unsigned)(pir_val_get_u64(&b) & (bits - 1u));
                    uint64_t res = ua;
                    if (amt != 0u) {
                        res = (inst->op == PIR_OP_ROTL)
                              ? (((ua << amt) | (ua >> (bits - amt))) & mask)
                              : (((ua >> amt) | (ua << (bits - amt))) & mask);
                    }
                    pir_val_set_u64(&r0, inst->ty, res);
                    break;
                }

                case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal b = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &a) || !interp_require_init(it, &b)) break;
                    uint32_t lanes = (inst->ty.kind == PIR_TYPE_VECTOR) ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                    PirScalarType sc = (inst->ty.kind == PIR_TYPE_VECTOR)
                                       ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        if (sc == PIR_SCALAR_F32) {
                            float fa = (float)read_lane_f64(&a, l, sc);
                            float fb = (float)read_lane_f64(&b, l, sc);
                            float fc = (inst->op == PIR_OP_FADD) ? (fa + fb)
                                     : (inst->op == PIR_OP_FSUB) ? (fa - fb)
                                     : (inst->op == PIR_OP_FMUL) ? (fa * fb) : (fa / fb);
                            write_lane_f64(&r0, l, sc, (double)fc);
                        } else {
                            double da = read_lane_f64(&a, l, sc);
                            double db = read_lane_f64(&b, l, sc);
                            double dc = (inst->op == PIR_OP_FADD) ? (da + db)
                                      : (inst->op == PIR_OP_FSUB) ? (da - db)
                                      : (inst->op == PIR_OP_FMUL) ? (da * db) : (da / db);
                            write_lane_f64(&r0, l, sc, dc);
                        }
                    }
                    break;
                }

                case PIR_OP_FABS: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &a)) break;
                    PirScalarType sc = (inst->ty.kind == PIR_TYPE_VECTOR)
                                       ? pir_vec_elem_scalar(inst->ty.u.vec)
                                       : inst->ty.u.scalar;
                    uint32_t lanes = (inst->ty.kind == PIR_TYPE_VECTOR)
                                     ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                    unsigned bits = pir_scalar_bits(sc, it->ptr_bytes);
                    uint64_t mask = (bits == 32u) ? 0x7FFFFFFFULL : 0x7FFFFFFFFFFFFFFFULL;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        write_lane_u64(&r0, l, bits, read_lane_u64(&a, l, bits) & mask);
                    }
                    break;
                }

                case PIR_OP_FMIN: case PIR_OP_FMAX: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal b = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &a) || !interp_require_init(it, &b)) break;
                    unsigned bits = (inst->ty.u.scalar == PIR_SCALAR_F32) ? 32u : 64u;
                    uint64_t ba = read_lane_u64(&a, 0u, bits);
                    uint64_t bb = read_lane_u64(&b, 0u, bits);
                    double da = 0.0, db = 0.0;
                    if (bits == 32u) {
                        uint32_t ba32 = (uint32_t)ba, bb32 = (uint32_t)bb;
                        float fa = 0.0f, fb = 0.0f;
                        memcpy(&fa, &ba32, 4u);
                        memcpy(&fb, &bb32, 4u);
                        da = (double)fa;
                        db = (double)fb;
                    } else {
                        memcpy(&da, &ba, 8u);
                        memcpy(&db, &bb, 8u);
                    }
                    uint64_t bc = 0u;
                    if (isnan(da)) {
                        bc = bb;
                    } else if (isnan(db)) {
                        bc = ba;
                    } else if (da == 0.0 && db == 0.0) {
                        bool sa = (ba >> (bits - 1u)) != 0u;
                        bool sb = (bb >> (bits - 1u)) != 0u;
                        bool neg = (inst->op == PIR_OP_FMIN) ? (sa || sb) : (sa && sb);
                        bc = neg ? (UINT64_C(1) << (bits - 1u)) : 0u;
                    } else {
                        bool pick_a = (inst->op == PIR_OP_FMIN) ? (da < db) : (da > db);
                        bc = pick_a ? ba : bb;
                    }
                    write_lane_u64(&r0, 0u, bits, bc);
                    break;
                }

                case PIR_OP_FSQRT: case PIR_OP_FLOOR: case PIR_OP_CEIL:
                case PIR_OP_FTRUNC: case PIR_OP_ROUND: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &a)) break;
                    PirScalarType sc = inst->ty.u.scalar;
                    if (sc == PIR_SCALAR_F32) {
                        float fa = (float)read_lane_f64(&a, 0u, sc);
                        float fc = (inst->op == PIR_OP_FSQRT)  ? sqrtf(fa)
                                 : (inst->op == PIR_OP_FLOOR)  ? floorf(fa)
                                 : (inst->op == PIR_OP_CEIL)   ? ceilf(fa)
                                 : (inst->op == PIR_OP_FTRUNC) ? truncf(fa) : roundf(fa);
                        write_lane_f64(&r0, 0u, sc, (double)fc);
                    } else {
                        double da = read_lane_f64(&a, 0u, sc);
                        double dc = (inst->op == PIR_OP_FSQRT)  ? sqrt(da)
                                  : (inst->op == PIR_OP_FLOOR)  ? floor(da)
                                  : (inst->op == PIR_OP_CEIL)   ? ceil(da)
                                  : (inst->op == PIR_OP_FTRUNC) ? trunc(da) : round(da);
                        write_lane_f64(&r0, 0u, sc, dc);
                    }
                    break;
                }

                case PIR_OP_FMA: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal b = eval_operand(it, &fr, &inst->operands[1]);
                    PirVal cv = eval_operand(it, &fr, &inst->operands[2]);
                    if (!interp_require_init(it, &a) || !interp_require_init(it, &b) ||
                        !interp_require_init(it, &cv)) break;
                    uint32_t lanes = (inst->ty.kind == PIR_TYPE_VECTOR) ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                    PirScalarType sc = (inst->ty.kind == PIR_TYPE_VECTOR)
                                       ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        if (sc == PIR_SCALAR_F32) {
                            float fa = (float)read_lane_f64(&a, l, sc);
                            float fb = (float)read_lane_f64(&b, l, sc);
                            float fc = (float)read_lane_f64(&cv, l, sc);
                            write_lane_f64(&r0, l, sc, (double)fmaf(fa, fb, fc));
                        } else {
                            double da = read_lane_f64(&a, l, sc);
                            double db = read_lane_f64(&b, l, sc);
                            double dc = read_lane_f64(&cv, l, sc);
                            write_lane_f64(&r0, l, sc, fma(da, db, dc));
                        }
                    }
                    break;
                }

                case PIR_OP_FNEG: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &a)) break;
                    uint32_t lanes = (inst->ty.kind == PIR_TYPE_VECTOR) ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                    PirScalarType sc = (inst->ty.kind == PIR_TYPE_VECTOR)
                                       ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar;
                    unsigned bits = pir_scalar_bits(sc, it->ptr_bytes);
                    uint64_t sign_bit = (bits == 32u) ? 0x80000000ULL : 0x8000000000000000ULL;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        write_lane_u64(&r0, l, bits, read_lane_u64(&a, l, bits) ^ sign_bit);
                    }
                    break;
                }

                case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
                case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U:
                case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
                case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U:
                case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal b = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &a) || !interp_require_init(it, &b)) break;
                    if (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_PTR) {
                        uint64_t pa = pir_interp_ptr_to_int(it, a.ptr);
                        uint64_t pb = pir_interp_ptr_to_int(it, b.ptr);
                        bool c = (inst->op == PIR_OP_CMP_EQ)   ? (pa == pb)
                               : (inst->op == PIR_OP_CMP_NE)   ? (pa != pb)
                               : (inst->op == PIR_OP_CMP_LT_U) ? (pa <  pb)
                               : (inst->op == PIR_OP_CMP_LE_U) ? (pa <= pb)
                               : (inst->op == PIR_OP_CMP_GT_U) ? (pa >  pb) : (pa >= pb);
                        pir_val_set_u64(&r0, pir_type_scalar(PIR_SCALAR_I8), c ? 1u : 0u);
                    } else {
                        bool is_vec = (inst->ty.kind == PIR_TYPE_VECTOR);
                        uint32_t lanes = is_vec ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                        PirScalarType sc = is_vec ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar;
                        unsigned bits = pir_scalar_bits(sc, it->ptr_bytes);
                        for (uint32_t l = 0u; l < lanes; ++l) {
                            uint64_t ua = read_lane_u64(&a, l, bits);
                            uint64_t ub = read_lane_u64(&b, l, bits);
                            int64_t sa = sext_u64(ua, bits), sb = sext_u64(ub, bits);
                            bool c = false;
                            if (inst->op == PIR_OP_CMP_EQ)        c = (ua == ub);
                            else if (inst->op == PIR_OP_CMP_NE)   c = (ua != ub);
                            else if (inst->op == PIR_OP_CMP_LT_S) c = (sa <  sb);
                            else if (inst->op == PIR_OP_CMP_LT_U) c = (ua <  ub);
                            else if (inst->op == PIR_OP_CMP_LE_S) c = (sa <= sb);
                            else if (inst->op == PIR_OP_CMP_LE_U) c = (ua <= ub);
                            else if (inst->op == PIR_OP_CMP_GT_S) c = (sa >  sb);
                            else if (inst->op == PIR_OP_CMP_GT_U) c = (ua >  ub);
                            else if (inst->op == PIR_OP_CMP_GE_S) c = (sa >= sb);
                            else                                  c = (ua >= ub);
                            if (is_vec) write_lane_u64(&r0, l, bits, c ? width_mask(bits) : 0u);
                            else        pir_val_set_u64(&r0, pir_type_scalar(PIR_SCALAR_I8), c ? 1u : 0u);
                        }
                    }
                    break;
                }

                case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT:
                case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
                case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE: case PIR_OP_FCMP_ULT:
                case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
                    PirVal a = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal b = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &a) || !interp_require_init(it, &b)) break;
                    bool is_vec = (inst->ty.kind == PIR_TYPE_VECTOR);
                    uint32_t lanes = is_vec ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                    PirScalarType sc = is_vec ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar;
                    unsigned bits = pir_scalar_bits(sc, it->ptr_bytes);
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        bool c = eval_fcmp_lane(inst->op, read_lane_f64(&a, l, sc), read_lane_f64(&b, l, sc));
                        if (is_vec) write_lane_u64(&r0, l, bits, c ? width_mask(bits) : 0u);
                        else        pir_val_set_u64(&r0, pir_type_scalar(PIR_SCALAR_I8), c ? 1u : 0u);
                    }
                    break;
                }

                case PIR_OP_SELECT: {
                    PirVal cond = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal tv   = eval_operand(it, &fr, &inst->operands[1]);
                    PirVal fv   = eval_operand(it, &fr, &inst->operands[2]);
                    if (inst->ty.kind == PIR_TYPE_VECTOR) {
                        if (!interp_require_init(it, &cond)) break;
                        uint32_t lanes = pir_vec_lanes(inst->ty.u.vec);
                        unsigned bits = pir_scalar_bits(pir_vec_elem_scalar(inst->ty.u.vec), it->ptr_bytes);
                        size_t bsz = (size_t)(bits / 8u);
                        uint64_t lmask = byte_mask_u64(bsz);
                        uint64_t all1 = width_mask(bits);
                        for (uint32_t l = 0u; l < lanes; ++l) {
                            uint64_t m = read_lane_u64(&cond, l, bits);
                            if (m != 0u && m != all1) {
                                pir_interp_fail(it, PIR_INTERP_UB, "invalid vector select mask lane");
                                break;
                            }
                            const PirVal *src_v = m ? &tv : &fv;
                            write_lane_u64(&r0, l, bits, read_lane_u64(src_v, l, bits));
                            size_t loff = (size_t)l * bsz;
                            r0.uninit_mask |= (((src_v->uninit_mask >> loff) & lmask) << loff);
                        }
                    } else {
                        uint8_t cb = 0u;
                        if (check_bool_i8(it, &cond, &cb)) {
                            r0 = cb ? tv : fv;
                        }
                    }
                    break;
                }

                case PIR_OP_ZEXT: case PIR_OP_SEXT: case PIR_OP_TRUNC: {
                    PirVal src = eval_operand(it, &fr, &inst->operands[0]);
                    if (inst->op == PIR_OP_SEXT && !interp_require_init(it, &src)) break;
                    bool is_vec = (inst->ty.kind == PIR_TYPE_VECTOR);
                    uint32_t lanes = is_vec ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                    unsigned sb = pir_scalar_bits(is_vec ? pir_vec_elem_scalar(src.ty.u.vec) : src.ty.u.scalar, it->ptr_bytes);
                    unsigned db = pir_scalar_bits(is_vec ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar, it->ptr_bytes);
                    size_t sbsz = (size_t)(sb / 8u);
                    size_t dbsz = (size_t)(db / 8u);
                    size_t keep_bsz = (sbsz < dbsz) ? sbsz : dbsz;
                    uint64_t kmask = byte_mask_u64(keep_bsz);
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        uint64_t uv = read_lane_u64(&src, l, sb);
                        uint64_t rv = (inst->op == PIR_OP_SEXT) ? ((uint64_t)sext_u64(uv, sb) & width_mask(db))
                                                                : (uv & width_mask(db));
                        write_lane_u64(&r0, l, db, rv);
                        if (inst->op != PIR_OP_SEXT && src.uninit_mask != 0u) {
                            uint64_t lum = (src.uninit_mask >> ((size_t)l * sbsz)) & kmask;
                            r0.uninit_mask |= (lum << ((size_t)l * dbsz));
                        }
                    }
                    break;
                }

                case PIR_OP_FPEXT: case PIR_OP_FPTRUNC: {
                    PirVal src = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &src)) break;
                    bool is_vec = (inst->ty.kind == PIR_TYPE_VECTOR);
                    uint32_t lanes = is_vec ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                    PirScalarType ss = is_vec ? pir_vec_elem_scalar(src.ty.u.vec) : src.ty.u.scalar;
                    PirScalarType ds = is_vec ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        write_lane_f64(&r0, l, ds, read_lane_f64(&src, l, ss));
                    }
                    break;
                }

                case PIR_OP_FPTOSI: case PIR_OP_FPTOUI: {
                    PirVal src = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &src)) break;
                    bool is_vec = (inst->ty.kind == PIR_TYPE_VECTOR);
                    uint32_t lanes = is_vec ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                    PirScalarType ss = is_vec ? pir_vec_elem_scalar(src.ty.u.vec) : src.ty.u.scalar;
                    unsigned db = pir_scalar_bits(is_vec ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar, it->ptr_bytes);
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        uint64_t rv = 0u;
                        if (!eval_fpto_int_lane(it, inst->op, inst->flags, db, read_lane_f64(&src, l, ss), &rv)) break;
                        write_lane_u64(&r0, l, db, rv);
                    }
                    break;
                }

                case PIR_OP_SITOFP: case PIR_OP_UITOFP: {
                    PirVal src = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &src)) break;
                    bool is_vec = (inst->ty.kind == PIR_TYPE_VECTOR);
                    uint32_t lanes = is_vec ? pir_vec_lanes(inst->ty.u.vec) : 1u;
                    unsigned sb = pir_scalar_bits(is_vec ? pir_vec_elem_scalar(src.ty.u.vec) : src.ty.u.scalar, it->ptr_bytes);
                    PirScalarType ds = is_vec ? pir_vec_elem_scalar(inst->ty.u.vec) : inst->ty.u.scalar;
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        uint64_t uv = read_lane_u64(&src, l, sb);
                        if (ds == PIR_SCALAR_F32) {
                            float fv = (inst->op == PIR_OP_SITOFP) ? (float)sext_u64(uv, sb) : (float)uv;
                            memcpy(r0.bytes + l * 4u, &fv, 4u);
                        } else {
                            double dv = (inst->op == PIR_OP_SITOFP) ? (double)sext_u64(uv, sb) : (double)uv;
                            write_lane_f64(&r0, l, ds, dv);
                        }
                    }
                    break;
                }

                case PIR_OP_PTRTOINT: {
                    PirVal src = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &src)) break;
                    pir_val_set_u64(&r0, inst->ty, pir_interp_ptr_to_int(it, src.ptr));
                    break;
                }

                case PIR_OP_INTTOPTR: {
                    PirVal src = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &src)) break;
                    r0.ptr = pir_interp_int_to_ptr(it, pir_val_get_u64(&src));
                    break;
                }

                case PIR_OP_ADDRSPACECAST: {
                    PirVal src = eval_operand(it, &fr, &inst->operands[0]);
                    r0.ptr = src.ptr;
                    r0.uninit_mask = src.uninit_mask;
                    memcpy(r0.bytes, src.bytes, it->ptr_bytes);
                    break;
                }

                case PIR_OP_BITCAST: {
                    PirVal src = eval_operand(it, &fr, &inst->operands[0]);
                    bool src_is_ptr = (src.ty.kind == PIR_TYPE_SCALAR && src.ty.u.scalar == PIR_SCALAR_PTR);
                    bool dst_is_ptr = (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_PTR);
                    size_t src_sz = type_byte_size(src.ty, it->ptr_bytes);
                    size_t dst_sz = type_byte_size(inst->ty, it->ptr_bytes);
                    if (src_is_ptr && dst_is_ptr) {
                        r0.ptr = src.ptr;
                        r0.uninit_mask = src.uninit_mask;
                        memcpy(r0.bytes, src.bytes, it->ptr_bytes);
                    } else if (src_is_ptr) {
                        uint8_t buf[64];
                        uint8_t init_arr[64];
                        memset(buf, 0, sizeof(buf));
                        memset(init_arr, 1, sizeof(init_arr));
                        if (src.uninit_mask == 0u) {
                            uint64_t a = pir_interp_ptr_to_int(it, src.ptr);
                            memcpy(buf, &a, it->ptr_bytes);
                        } else {
                            memcpy(buf, src.bytes, it->ptr_bytes);
                            unpack_init_arr(src.uninit_mask, init_arr, it->ptr_bytes);
                        }
                        interp_endian_conv(it, buf, src.ty);
                        interp_endian_conv(it, buf, inst->ty);
                        interp_endian_conv(it, init_arr, src.ty);
                        interp_endian_conv(it, init_arr, inst->ty);
                        memcpy(r0.bytes, buf, sizeof(r0.bytes));
                        r0.uninit_mask = pack_uninit_mask(init_arr, dst_sz);
                    } else if (dst_is_ptr) {
                        uint8_t buf[64];
                        uint8_t init_arr[64];
                        memset(buf, 0, sizeof(buf));
                        memset(init_arr, 1, sizeof(init_arr));
                        memcpy(buf, src.bytes, sizeof(buf));
                        unpack_init_arr(src.uninit_mask, init_arr, src_sz);
                        interp_endian_conv(it, buf, src.ty);
                        interp_endian_conv(it, buf, inst->ty);
                        interp_endian_conv(it, init_arr, src.ty);
                        interp_endian_conv(it, init_arr, inst->ty);
                        memcpy(r0.bytes, buf, it->ptr_bytes);
                        r0.uninit_mask = pack_uninit_mask(init_arr, it->ptr_bytes);
                        if (r0.uninit_mask == 0u) {
                            uint64_t a = 0u;
                            memcpy(&a, buf, it->ptr_bytes);
                            r0.ptr = pir_interp_int_to_ptr(it, a);
                        }
                    } else {
                        uint8_t buf[64];
                        uint8_t init_arr[64];
                        memset(buf, 0, sizeof(buf));
                        memset(init_arr, 1, sizeof(init_arr));
                        memcpy(buf, src.bytes, sizeof(buf));
                        unpack_init_arr(src.uninit_mask, init_arr, src_sz);
                        interp_endian_conv(it, buf, src.ty);
                        interp_endian_conv(it, buf, inst->ty);
                        interp_endian_conv(it, init_arr, src.ty);
                        interp_endian_conv(it, init_arr, inst->ty);
                        memcpy(r0.bytes, buf, sizeof(r0.bytes));
                        r0.uninit_mask = pack_uninit_mask(init_arr, dst_sz);
                    }
                    break;
                }

                case PIR_OP_SPLAT: {
                    PirVal sc = eval_operand(it, &fr, &inst->operands[0]);
                    uint32_t lanes = pir_vec_lanes(inst->ty.u.vec);
                    size_t esz = pir_scalar_bits(pir_vec_elem_scalar(inst->ty.u.vec), it->ptr_bytes) / 8u;
                    uint64_t elem_um = sc.uninit_mask & byte_mask_u64(esz);
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        memcpy(r0.bytes + l * esz, sc.bytes, esz);
                        r0.uninit_mask |= (elem_um << ((size_t)l * esz));
                    }
                    break;
                }

                case PIR_OP_EXTRACT: {
                    PirVal v = eval_operand(it, &fr, &inst->operands[0]);
                    size_t esz = pir_scalar_bits(pir_vec_elem_scalar(inst->ty.u.vec), it->ptr_bytes) / 8u;
                    size_t loff = (size_t)inst->imm_u64 * esz;
                    memcpy(r0.bytes, v.bytes + loff, esz);
                    r0.uninit_mask = (v.uninit_mask >> loff) & byte_mask_u64(esz);
                    break;
                }

                case PIR_OP_INSERT: {
                    PirVal v = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal s = eval_operand(it, &fr, &inst->operands[1]);
                    size_t esz = pir_scalar_bits(pir_vec_elem_scalar(inst->ty.u.vec), it->ptr_bytes) / 8u;
                    size_t loff = (size_t)inst->imm_u64 * esz;
                    uint64_t lmask = byte_mask_u64(esz);
                    memcpy(r0.bytes, v.bytes, sizeof(r0.bytes));
                    memcpy(r0.bytes + loff, s.bytes, esz);
                    r0.uninit_mask = (v.uninit_mask & ~(lmask << loff)) | ((s.uninit_mask & lmask) << loff);
                    break;
                }

                case PIR_OP_SHUFFLE: {
                    PirVal v1 = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal v2 = eval_operand(it, &fr, &inst->operands[1]);
                    uint32_t lanes = pir_vec_lanes(inst->ty.u.vec);
                    size_t esz = pir_scalar_bits(pir_vec_elem_scalar(inst->ty.u.vec), it->ptr_bytes) / 8u;
                    uint64_t lmask = byte_mask_u64(esz);
                    for (uint32_t l = 0u; l < lanes; ++l) {
                        uint8_t idx = inst->shuffle_mask[l];
                        const PirVal *src_v = (idx < lanes) ? &v1 : &v2;
                        size_t src_off = (size_t)((idx < lanes) ? idx : (idx - lanes)) * esz;
                        memcpy(r0.bytes + l * esz, src_v->bytes + src_off, esz);
                        r0.uninit_mask |= (((src_v->uninit_mask >> src_off) & lmask) << ((size_t)l * esz));
                    }
                    break;
                }

                case PIR_OP_ALLOCA_PTR: {
                    PirInstId cur_iid = blk->insts.data[j];
                    uint32_t aid = fr.static_allocas[cur_iid];
                    if (aid == 0u) {
                        aid = pir_interp_alloc_new(it, (size_t)inst->imm_u64, inst->align,
                                                   false, false, false);
                        if (aid == 0u) break;
                        fr.static_allocas[cur_iid] = aid;
                        PIR_VEC_PUSH(&fr.stack_allocs, aid);
                    }
                    r0.ptr.alloc_id = aid;
                    r0.ptr.offset   = 0;
                    break;
                }

                case PIR_OP_ALLOCA_DYN: {
                    PirVal szv = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &szv)) break;
                    uint64_t sz = pir_val_get_u64(&szv);
                    uint32_t aid = pir_interp_alloc_new(it, (size_t)sz, inst->align,
                                                        false, false, false);
                    if (aid == 0u) break;
                    PIR_VEC_PUSH(&fr.dyn_stack_allocs, aid);
                    r0.ptr.alloc_id = aid;
                    r0.ptr.offset   = 0;
                    break;
                }

                case PIR_OP_STACKSAVE: {
                    /* Encode frame_id + monotonic token_id inside a sentinel pointer. */
                    uint32_t tid = ++fr.next_save_id;
                    StackSaveMark m = { tid, fr.dyn_stack_allocs.len };
                    PIR_VEC_PUSH(&fr.active_saves, m);
                    r0.ptr.alloc_id = 0x80000000u | (fr.frame_id & 0x7FFFFFFFu);
                    r0.ptr.offset   = (int64_t)tid;
                    break;
                }

                case PIR_OP_STACKRESTORE: {
                    PirVal sp = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &sp)) break;
                    uint32_t expected_tag = 0x80000000u | (fr.frame_id & 0x7FFFFFFFu);
                    if (sp.ptr.alloc_id != expected_tag || sp.ptr.offset <= 0 ||
                        sp.ptr.offset > (int64_t)UINT32_MAX) {
                        pir_interp_fail(it, PIR_INTERP_UB, "invalid stackrestore token");
                        break;
                    }
                    uint32_t tid = (uint32_t)sp.ptr.offset;
                    uint32_t found_idx = PIR_INVALID_ID;
                    for (uint32_t k = 0u; k < fr.active_saves.len; ++k) {
                        if (fr.active_saves.data[k].token_id == tid) {
                            found_idx = k;
                            break;
                        }
                    }
                    if (found_idx == PIR_INVALID_ID) {
                        pir_interp_fail(it, PIR_INTERP_UB, "stale or invalid stackrestore token");
                        break;
                    }
                    uint32_t mark = fr.active_saves.data[found_idx].dyn_mark;
                    for (uint32_t k = mark; k < fr.dyn_stack_allocs.len; ++k) {
                        it->allocs.data[fr.dyn_stack_allocs.data[k]].alive = false;
                    }
                    fr.dyn_stack_allocs.len = mark;
                    /* Keep found_idx valid for repeated restores, invalidate any inner saves. */
                    fr.active_saves.len = found_idx + 1u;
                    break;
                }

                case PIR_OP_PTR_ADD: {
                    PirVal base = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal offv = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &base) || !interp_require_init(it, &offv)) break;
                    unsigned obits = pir_scalar_bits(inst->ty.u.scalar, it->ptr_bytes);
                    int64_t delta = sext_u64(pir_val_get_u64(&offv), obits);
                    if (obits > (unsigned)it->ptr_bytes * 8u) {
                        delta = pir_trunc_ptr_offset(delta, (uint32_t)it->ptr_bytes);
                    }
                    if ((base.ptr.alloc_id & 0x80000000u) != 0u) {
                        /* Never allow ptr_add on a stacksave token to forge another stacksave token. */
                        if (inst->flags & PIR_FLAG_INBOUNDS) {
                            pir_interp_fail(it, PIR_INTERP_UB, "ptr_add [inbounds] on stacksave token");
                            break;
                        }
                        uint64_t raw = pir_interp_ptr_to_int(it, base.ptr) + (uint64_t)delta;
                        r0.ptr.alloc_id = 0u;
                        r0.ptr.offset   = pir_trunc_ptr_offset((int64_t)raw, (uint32_t)it->ptr_bytes);
                        break;
                    }
                    int64_t next_off = (int64_t)((uint64_t)base.ptr.offset + (uint64_t)delta);
                    if (inst->flags & PIR_FLAG_INBOUNDS) {
                        if (base.ptr.alloc_id == 0u) {
                            if (base.ptr.offset != 0 || delta != 0) {
                                pir_interp_fail(it, PIR_INTERP_UB, "ptr_add [inbounds] on null/invalid pointer");
                                break;
                            }
                        } else if (base.ptr.alloc_id >= it->allocs.len ||
                                   !it->allocs.data[base.ptr.alloc_id].alive) {
                            pir_interp_fail(it, PIR_INTERP_UB, "ptr_add [inbounds] on dead allocation");
                            break;
                        } else if (it->allocs.data[base.ptr.alloc_id].is_func) {
                            pir_interp_fail(it, PIR_INTERP_UB, "ptr_add [inbounds] on function pointer");
                            break;
                        } else {
                            size_t sz = it->allocs.data[base.ptr.alloc_id].size;
                            if (base.ptr.offset < 0 || (uint64_t)base.ptr.offset > sz ||
                                next_off < 0 || (uint64_t)next_off > sz) {
                                pir_interp_fail(it, PIR_INTERP_UB,
                                                "ptr_add [inbounds] out of object bounds (offset %" PRId64 ", size %zu)",
                                                next_off, sz);
                                break;
                            }
                        }
                    } else if (it->ptr_bytes == 2u) {
                        uint16_t u16 = (uint16_t)((uint16_t)base.ptr.offset + (uint16_t)delta);
                        if (base.ptr.alloc_id != 0u && base.ptr.alloc_id < it->allocs.len &&
                            (size_t)u16 <= it->allocs.data[base.ptr.alloc_id].size) {
                            next_off = (int64_t)u16;
                        } else {
                            next_off = (int64_t)(int16_t)u16;
                        }
                    } else if (it->ptr_bytes == 4u) {
                        uint32_t u32 = (uint32_t)((uint32_t)base.ptr.offset + (uint32_t)delta);
                        if (base.ptr.alloc_id != 0u && base.ptr.alloc_id < it->allocs.len &&
                            (size_t)u32 <= it->allocs.data[base.ptr.alloc_id].size) {
                            next_off = (int64_t)u32;
                        } else {
                            next_off = (int64_t)(int32_t)u32;
                        }
                    }
                    r0.ptr.alloc_id = base.ptr.alloc_id;
                    r0.ptr.offset   = next_off;
                    break;
                }

                case PIR_OP_LOAD: {
                    PirVal p = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &p)) break;
                    bool is_vol = (inst->flags & PIR_FLAG_VOLATILE) != 0u;
                    if (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_PTR) {
                        if (is_vol) {
                            pir_interp_mem_read_ptr(it, p.ptr, &r0.ptr, inst->align);
                        } else {
                            interp_mem_read_ptr_val(it, p.ptr, &r0, inst->align);
                        }
                    } else {
                        size_t sz = type_byte_size(inst->ty, it->ptr_bytes);
                        if (is_vol) {
                            if (pir_interp_mem_read(it, p.ptr, r0.bytes, sz, inst->align)) {
                                interp_endian_conv(it, r0.bytes, inst->ty);
                            }
                        } else {
                            uint8_t init_arr[64];
                            memset(init_arr, 1, sizeof(init_arr));
                            if (interp_mem_read_with_init(it, p.ptr, r0.bytes, init_arr, sz, inst->align)) {
                                interp_endian_conv(it, r0.bytes, inst->ty);
                                interp_endian_conv(it, init_arr, inst->ty);
                                r0.uninit_mask = pack_uninit_mask(init_arr, sz);
                            }
                        }
                    }
                    break;
                }

                case PIR_OP_STORE: {
                    PirVal val = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal p   = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &p)) break;
                    if ((inst->flags & PIR_FLAG_VOLATILE) != 0u && !interp_require_init(it, &val)) break;
                    if (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_PTR) {
                        interp_mem_write_ptr_val(it, p.ptr, &val, inst->align);
                    } else {
                        size_t sz = type_byte_size(inst->ty, it->ptr_bytes);
                        PirVal tv = val;
                        tv.ty = inst->ty;
                        interp_mem_write_val(it, p.ptr, &tv, sz, inst->align, true);
                    }
                    break;
                }

                case PIR_OP_ATOMIC_LOAD: {
                    PirVal p = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &p)) break;
                    uint32_t nat = (uint32_t)type_byte_size(inst->ty, it->ptr_bytes);
                    if (inst->ty.u.scalar == PIR_SCALAR_PTR) {
                        pir_interp_mem_read_ptr(it, p.ptr, &r0.ptr, nat);
                    } else {
                        if (pir_interp_mem_read(it, p.ptr, r0.bytes, nat, nat)) {
                            interp_endian_conv(it, r0.bytes, inst->ty);
                        }
                    }
                    break;
                }

                case PIR_OP_ATOMIC_STORE: {
                    PirVal val = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal p   = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &val) || !interp_require_init(it, &p)) break;
                    uint32_t nat = (uint32_t)type_byte_size(inst->ty, it->ptr_bytes);
                    if (inst->ty.u.scalar == PIR_SCALAR_PTR) {
                        pir_interp_mem_write_ptr(it, p.ptr, val.ptr, nat);
                    } else {
                        uint8_t tmp[16];
                        memcpy(tmp, val.bytes, nat);
                        interp_endian_conv(it, tmp, inst->ty);
                        pir_interp_mem_write(it, p.ptr, tmp, nat, nat);
                    }
                    break;
                }

                case PIR_OP_ATOMIC_RMW: {
                    PirVal p   = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal val = eval_operand(it, &fr, &inst->operands[1]);
                    if (!interp_require_init(it, &p) || !interp_require_init(it, &val)) break;
                    uint32_t nat = (uint32_t)type_byte_size(inst->ty, it->ptr_bytes);
                    if (inst->ty.u.scalar == PIR_SCALAR_PTR) {
                        if (!pir_interp_mem_read_ptr(it, p.ptr, &r0.ptr, nat)) break;
                        if (inst->rmw_op == PIR_RMW_XCHG) {
                            pir_interp_mem_write_ptr(it, p.ptr, val.ptr, nat);
                        } else {
                            pir_interp_fail(it, PIR_INTERP_UB, "non-xchg atomic_rmw on ptr");
                        }
                    } else {
                        if (!pir_interp_mem_read(it, p.ptr, r0.bytes, nat, nat)) break;
                        interp_endian_conv(it, r0.bytes, inst->ty);
                        unsigned bits = nat * 8u;
                        uint64_t old_v = pir_val_get_u64(&r0);
                        uint64_t arg_v = pir_val_get_u64(&val);
                        uint64_t nxt = 0u;
                        switch (inst->rmw_op) {
                            case PIR_RMW_ADD:  nxt = old_v + arg_v; break;
                            case PIR_RMW_SUB:  nxt = old_v - arg_v; break;
                            case PIR_RMW_AND:  nxt = old_v & arg_v; break;
                            case PIR_RMW_OR:   nxt = old_v | arg_v; break;
                            case PIR_RMW_XOR:  nxt = old_v ^ arg_v; break;
                            case PIR_RMW_XCHG: nxt = arg_v;         break;
                            case PIR_RMW_NAND: nxt = ~(old_v & arg_v); break;
                            case PIR_RMW_MIN_S: nxt = (sext_u64(old_v, bits) < sext_u64(arg_v, bits)) ? old_v : arg_v; break;
                            case PIR_RMW_MIN_U: nxt = ((old_v & width_mask(bits)) < (arg_v & width_mask(bits))) ? old_v : arg_v; break;
                            case PIR_RMW_MAX_S: nxt = (sext_u64(old_v, bits) > sext_u64(arg_v, bits)) ? old_v : arg_v; break;
                            case PIR_RMW_MAX_U: nxt = ((old_v & width_mask(bits)) > (arg_v & width_mask(bits))) ? old_v : arg_v; break;
                        }
                        PirVal nv;
                        pir_val_set_u64(&nv, inst->ty, nxt & width_mask(bits));
                        uint8_t tmp[16];
                        memcpy(tmp, nv.bytes, nat);
                        interp_endian_conv(it, tmp, inst->ty);
                        pir_interp_mem_write(it, p.ptr, tmp, nat, nat);
                    }
                    break;
                }

                case PIR_OP_ATOMIC_CMPXCHG: {
                    PirVal p    = eval_operand(it, &fr, &inst->operands[0]);
                    PirVal expv = eval_operand(it, &fr, &inst->operands[1]);
                    PirVal newv = eval_operand(it, &fr, &inst->operands[2]);
                    if (!interp_require_init(it, &p) || !interp_require_init(it, &expv) ||
                        !interp_require_init(it, &newv)) break;
                    uint32_t nat = (uint32_t)type_byte_size(inst->ty, it->ptr_bytes);
                    if (!pir_interp_check_access(it, p.ptr, nat, nat, true, true)) break;
                    if (inst->ty.u.scalar == PIR_SCALAR_PTR) {
                        if (!pir_interp_mem_read_ptr(it, p.ptr, &r0.ptr, nat)) break;
                        bool eq = (pir_interp_ptr_to_int(it, r0.ptr) == pir_interp_ptr_to_int(it, expv.ptr));
                        if (eq) pir_interp_mem_write_ptr(it, p.ptr, newv.ptr, nat);
                        pir_val_set_u64(&r1, pir_type_scalar(PIR_SCALAR_I8), eq ? 1u : 0u);
                    } else {
                        if (!pir_interp_mem_read(it, p.ptr, r0.bytes, nat, nat)) break;
                        interp_endian_conv(it, r0.bytes, inst->ty);
                        bool eq = (memcmp(r0.bytes, expv.bytes, nat) == 0);
                        if (eq) {
                            uint8_t tmp[16];
                            memcpy(tmp, newv.bytes, nat);
                            interp_endian_conv(it, tmp, inst->ty);
                            pir_interp_mem_write(it, p.ptr, tmp, nat, nat);
                        }
                        pir_val_set_u64(&r1, pir_type_scalar(PIR_SCALAR_I8), eq ? 1u : 0u);
                    }
                    break;
                }

                case PIR_OP_FENCE:
                    break; /* Single-threaded sequential consistency */

                case PIR_OP_VA_START:
                    interp_exec_va_start(it, &fr, fn, inst);
                    break;

                case PIR_OP_CALL:
                case PIR_OP_CALL_INDIRECT: {
                    PirFuncId cid = PIR_INVALID_ID;
                    if (inst->op == PIR_OP_CALL) {
                        cid = inst->operands[0].u.sym.id;
                    } else if (!interp_resolve_indirect_callee(it, &fr, inst, "call_indirect", &cid)) {
                        break;
                    }
                    uint32_t nargs = inst->operand_count - 1u;
                    PirVal *cargs = nargs ? (PirVal *)malloc(nargs * sizeof(PirVal)) : NULL;
                    PirCallArgMeta *cmeta = nargs ? (PirCallArgMeta *)calloc(nargs, sizeof(PirCallArgMeta)) : NULL;
                    if (nargs && (!cargs || !cmeta)) abort();
                    for (uint32_t k = 0u; k < nargs; ++k) {
                        const PirOperand *aop = &inst->operands[1u + k];
                        cargs[k] = eval_operand(it, &fr, aop);
                        cmeta[k].byval_size     = aop->call_byval_size;
                        cmeta[k].byval_align    = aop->call_byval_align;
                        cmeta[k].stack_align    = aop->call_stack_align;
                        cmeta[k].force_stack    = aop->call_force_stack;
                        cmeta[k].group_words    = aop->call_group_words;
                    }
                    if (inst->op == PIR_OP_CALL &&
                        !it->mod->funcs.data[cid].is_defined &&
                        strcmp(it->mod->funcs.data[cid].name, "__pir_setjmp") == 0 &&
                        nargs >= 1u) {
                        SetjmpCheckpoint cp;
                        memset(&cp, 0, sizeof(cp));
                        bool sj_sret = (inst->ty.kind == PIR_TYPE_SCALAR &&
                                        inst->ty.u.scalar == PIR_SCALAR_VOID && nargs == 2u);
                        cp.has_out = sj_sret;
                        if (sj_sret) {
                            if (interp_require_init(it, &cargs[0]) && interp_require_init(it, &cargs[1])) {
                                cp.out = cargs[0].ptr;
                                cp.jb  = cargs[1].ptr;
                                uint32_t z32 = 0u;
                                pir_interp_mem_write(it, cp.out, &z32, 4u, 1u);
                            }
                        } else if (interp_require_init(it, &cargs[0])) {
                            cp.jb  = cargs[0].ptr;
                            if (inst->results[0] != PIR_INVALID_ID) {
                                pir_val_set_u64(&r0, fn->values.data[inst->results[0]].type, 0u);
                            }
                            if (inst->results[1] != PIR_INVALID_ID) {
                                pir_val_set_u64(&r1, fn->values.data[inst->results[1]].type, 0u);
                            }
                        }
                        cp.blk  = cur_blk;
                        cp.j    = j;
                        cp.res  = inst->results[0];
                        cp.res1 = inst->results[1];
                        bool updated = false;
                        for (uint32_t s = 0u; s < fr.setjmps.len; ++s) {
                            if (fr.setjmps.data[s].jb.alloc_id == cp.jb.alloc_id &&
                                fr.setjmps.data[s].jb.offset   == cp.jb.offset) {
                                fr.setjmps.data[s] = cp;
                                updated = true;
                                break;
                            }
                        }
                        if (!updated) {
                            PIR_VEC_PUSH(&fr.setjmps, cp);
                        }
                    } else {
                        fr.active_lpad_id = inst->unwind_lpad_id;
                        uint32_t got_rc = pir_inst_result_count(inst);
                        if (got_rc <= 1u) {
                            exec_call_target(it, cid, inst->sig_id, cargs, cmeta, nargs, &r0, 1u);
                        } else {
                            PirVal stack_rets[8];
                            PirVal *mrets = (got_rc <= 8u) ? stack_rets : (PirVal *)calloc(got_rc, sizeof(PirVal));
                            if (!mrets) abort();
                            if (got_rc <= 8u) memset(stack_rets, 0, got_rc * sizeof(PirVal));
                            exec_call_target(it, cid, inst->sig_id, cargs, cmeta, nargs, mrets, got_rc);
                            if (it->status == PIR_INTERP_OK && !it->exited && !it->unwinding) {
                                r0 = mrets[0];
                                r1 = mrets[1];
                                for (uint32_t mr = 2u; mr < got_rc; ++mr) {
                                    PirValueId rv = pir_inst_result(inst, mr);
                                    if (rv != PIR_INVALID_ID) fr.vals[rv] = mrets[mr];
                                }
                            }
                            if (mrets != stack_rets) free(mrets);
                        }
                        fr.active_lpad_id = 0u;
                    }
                    free(cmeta);
                    free(cargs);
                    break;
                }

                case PIR_OP_TRAP_IF: {
                    PirVal cond = eval_operand(it, &fr, &inst->operands[0]);
                    uint8_t cb = 0u;
                    if (check_bool_i8(it, &cond, &cb) && cb != 0u) {
                        pir_interp_fail(it, PIR_INTERP_TRAP, "executed trap_if with non-zero condition");
                    }
                    break;
                }

                case PIR_OP_DBG_DECLARE:
                case PIR_OP_DBG_VALUE:
                    /* Strict non-semantic invariant: zero runtime effect. */
                    break;

                case PIR_OP_TAILCALL:
                case PIR_OP_TAILCALL_INDIRECT: {
                    PirFuncId cid = PIR_INVALID_ID;
                    if (inst->op == PIR_OP_TAILCALL) {
                        cid = inst->operands[0].u.sym.id;
                    } else if (!interp_resolve_indirect_callee(it, &fr, inst, "tailcall_indirect", &cid)) {
                        break;
                    }
                    uint32_t nargs = inst->operand_count - 1u;
                    PirVal *cargs = nargs ? (PirVal *)malloc(nargs * sizeof(PirVal)) : NULL;
                    if (nargs && !cargs) abort();
                    for (uint32_t k = 0u; k < nargs; ++k) {
                        cargs[k] = eval_operand(it, &fr, &inst->operands[1u + k]);
                    }
                    if (it->mod->funcs.data[cid].naked_asm != NULL) {
                        free(cargs);
                        pir_interp_fail(it, PIR_INTERP_ERR, "cannot interpret naked assembly function '@%s'",
                                        it->mod->funcs.data[cid].name);
                        break;
                    }
                    if (!it->mod->funcs.data[cid].is_defined) {
                        exec_call_target(it, cid, inst->sig_id, cargs, NULL, nargs, out_rets, out_ret_cap);
                        free(cargs);
                        returned = true;
                    } else {
                        tail_cid        = cid;
                        next_tail_args  = cargs;
                        next_tail_nargs = nargs;
                        do_tail         = true;
                    }
                    break;
                }

                case PIR_OP_JMP:
                    transfer_branch(it, &fr, &inst->targets[0], &cur_blk);
                    break;

                case PIR_OP_BR: {
                    PirVal cond = eval_operand(it, &fr, &inst->operands[0]);
                    uint8_t cb = 0u;
                    if (check_bool_i8(it, &cond, &cb)) {
                        transfer_branch(it, &fr, cb ? &inst->targets[0] : &inst->targets[1], &cur_blk);
                    }
                    break;
                }

                case PIR_OP_SWITCH: {
                    PirVal sv = eval_operand(it, &fr, &inst->operands[0]);
                    if (!interp_require_init(it, &sv)) break;
                    unsigned bits = pir_scalar_bits(inst->ty.u.scalar, it->ptr_bytes);
                    uint64_t mask = width_mask(bits);
                    uint64_t val = pir_val_get_u64(&sv) & mask;
                    const PirBranchTarget *chosen = &inst->targets[0];
                    for (uint32_t c = 0u; c < inst->switch_case_count; ++c) {
                        const PirSwitchCase *sc = &inst->switch_cases[c];
                        uint64_t lo = (sc->lo_neg ? (UINT64_C(0) - sc->lo_lo) : sc->lo_lo) & mask;
                        if (sc->is_range) {
                            uint64_t hi = (sc->hi_neg ? (UINT64_C(0) - sc->hi_lo) : sc->hi_lo) & mask;
                            bool matched;
                            if (sc->is_signed_range) {
                                int64_t sval = sext_u64(val, bits);
                                int64_t slo  = sext_u64(lo, bits);
                                int64_t shi  = sext_u64(hi, bits);
                                matched = (sval >= slo && sval <= shi);
                            } else {
                                matched = (val >= lo && val <= hi);
                            }
                            if (matched) {
                                chosen = &sc->target;
                                break;
                            }
                        } else if (lo == val) {
                            chosen = &sc->target;
                            break;
                        }
                    }
                    transfer_branch(it, &fr, chosen, &cur_blk);
                    break;
                }

                case PIR_OP_RET:
                    if (out_rets) {
                        for (uint32_t mr = 0u; mr < inst->operand_count && mr < out_ret_cap; ++mr) {
                            out_rets[mr] = eval_operand(it, &fr, &inst->operands[mr]);
                        }
                    }
                    returned = true;
                    break;

                case PIR_OP_TRAP:
                    pir_interp_fail(it, PIR_INTERP_TRAP, "executed trap instruction");
                    break;

                case PIR_OP_UNREACHABLE:
                    pir_interp_fail(it, PIR_INTERP_UB, "executed unreachable instruction");
                    break;

                /* HIR-only / always-lowered opcodes (rejected by LIR verifier before execution). */
                case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
                case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
                case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U:
                case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
                case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
                case PIR_OP_ALLOCA:
                case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
                case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
                case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
                case PIR_OP_VA_COPY: case PIR_OP_VA_END:
                case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
                    pir_interp_fail(it, PIR_INTERP_ERR, "HIR-only opcode reached LIR interpreter");
                    break;
            }

            if (it->unwinding) {
                for (uint32_t s = 0u; s < fr.setjmps.len; ++s) {
                    const SetjmpCheckpoint *cp = &fr.setjmps.data[s];
                    if (cp->jb.alloc_id == it->unwind_target_jb.alloc_id &&
                        cp->jb.offset   == it->unwind_target_jb.offset) {
                        uint32_t uval = it->unwind_val ? it->unwind_val : 1u;
                        it->unwinding = false;
                        if (cp->has_out) {
                            uint32_t v32 = uval;
                            if (interp_is_be(it)) bswap_inplace((uint8_t *)&v32, 4u);
                            pir_interp_mem_write(it, cp->out, &v32, 4u, 1u);
                        } else if (cp->res != PIR_INVALID_ID && cp->res1 != PIR_INVALID_ID) {
                            bool be = interp_is_be(it);
                            PirType t0 = fn->values.data[cp->res].type;
                            PirType t1 = fn->values.data[cp->res1].type;
                            pir_val_set_u64(&fr.vals[cp->res],  t0, be ? (uval >> 16u) : (uval & 0xFFFFu));
                            pir_val_set_u64(&fr.vals[cp->res1], t1, be ? (uval & 0xFFFFu) : (uval >> 16u));
                        } else if (cp->res != PIR_INVALID_ID) {
                            pir_val_set_u64(&fr.vals[cp->res], fn->values.data[cp->res].type, uval);
                        }
                        cur_blk = cp->blk;
                        start_j = cp->j + 1u;
                        break;
                    }
                }
                break;
            }
            if (it->status == PIR_INTERP_OK && !it->exited) {
                if (inst->results[0] != PIR_INVALID_ID) fr.vals[inst->results[0]] = r0;
                if (inst->results[1] != PIR_INVALID_ID) fr.vals[inst->results[1]] = r1;
            }
            if (pir_op_is_terminator(inst->op)) {
                break;
            }
        }
    }

    /* Reclaim all stack allocations of this frame (catches dangling stack ptr UAF!). */
    for (uint32_t k = 0u; k < fr.stack_allocs.len; ++k) {
        it->allocs.data[fr.stack_allocs.data[k]].alive = false;
    }
    for (uint32_t k = 0u; k < fr.dyn_stack_allocs.len; ++k) {
        it->allocs.data[fr.dyn_stack_allocs.data[k]].alive = false;
    }
    PIR_VEC_FREE(&fr.stack_allocs);
    PIR_VEC_FREE(&fr.dyn_stack_allocs);
    PIR_VEC_FREE(&fr.active_saves);
    PIR_VEC_FREE(&fr.setjmps);
    free(fr.static_allocas);
    free(fr.vals);
    if (do_tail && it->status == PIR_INTERP_OK && !it->exited && !it->unwinding) {
        free(tail_args);
        tail_args = next_tail_args;
        args      = tail_args;
        arg_meta  = NULL;
        arg_count = next_tail_nargs;
        fn        = &it->mod->funcs.data[tail_cid];
        goto tail_enter;
    }
    free(next_tail_args);
    free(tail_args);
    it->cur_frame = saved_frame;
    it->call_depth--;
    return it->status == PIR_INTERP_OK;
}

/* =========================================================================
 * Module Initialization & Entry Point
 * ========================================================================= */

static void interp_encode_u64(uint8_t *buf, uint64_t val, size_t sz, bool be) {
    for (size_t i = 0u; i < sz; ++i) {
        size_t sh = be ? ((sz - 1u - i) * 8u) : (i * 8u);
        buf[i] = (uint8_t)((val >> sh) & 0xFFu);
    }
}

static bool interp_write_int_gitem(PirInterp *it, PirPtr dst, const PirGlobalItem *gi, size_t sz) {
    uint8_t tmp[16];
    bool be = interp_is_be(it);
    if (sz == 16u) {
        uint64_t lo = gi->int_lo;
        uint64_t hi = gi->int_hi;
        if (gi->int_neg) {
            lo = UINT64_C(0) - lo;
            hi = ~hi + (lo == 0u ? 1u : 0u);
        }
        if (be) {
            interp_encode_u64(tmp, hi, 8u, true);
            interp_encode_u64(tmp + 8u, lo, 8u, true);
        } else {
            interp_encode_u64(tmp, lo, 8u, false);
            interp_encode_u64(tmp + 8u, hi, 8u, false);
        }
        return pir_interp_mem_write(it, dst, tmp, 16u, 1u);
    }
    if (sz > 0u && sz <= 8u) {
        uint64_t x = gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo;
        interp_encode_u64(tmp, x, sz, be);
        return pir_interp_mem_write(it, dst, tmp, sz, 1u);
    }
    pir_interp_fail(it, PIR_INTERP_ERR, "invalid scalar integer global size %zu", sz);
    return false;
}

static size_t compute_global_size(const PirGlobal *g, uint8_t ptr_bytes) {
    if (g->has_type && (g->type.kind == PIR_TYPE_SCALAR || g->type.kind == PIR_TYPE_VECTOR)) {
        size_t sz = type_byte_size(g->type, ptr_bytes);
        return sz > 0u ? sz : 1u;
    }
    uint64_t total = 0u;
    for (uint32_t k = 0u; k < g->item_count; ++k) {
        const PirGlobalItem *gi = &g->items[k];
        uint64_t add = 0u;
        switch (gi->kind) {
            case PIR_GITEM_BYTES: add = gi->len; break;
            case PIR_GITEM_ZERO:  add = gi->len ? gi->len : 1u; break;
            case PIR_GITEM_INT:
                add = (gi->item_scalar != PIR_SCALAR_VOID)
                      ? (pir_scalar_bits(gi->item_scalar, ptr_bytes) / 8u) : 1u;
                break;
            case PIR_GITEM_FLOAT:
                add = (gi->item_scalar != PIR_SCALAR_VOID)
                      ? (pir_scalar_bits(gi->item_scalar, ptr_bytes) / 8u) : 8u;
                break;
            case PIR_GITEM_RELOC: add = ptr_bytes; break;
            case PIR_GITEM_REL32: add = 4u; break;
        }
        if (add > PIR_MAX_ALLOC_SIZE || total > PIR_MAX_ALLOC_SIZE - add) {
            return (size_t)(PIR_MAX_ALLOC_SIZE + 1u);
        }
        total += add;
    }
    return total > 0u ? (size_t)total : 1u;
}

static bool init_globals(PirInterp *it) {
    const PirModule *mod = it->mod;
    /* Reserve AllocId 0 as NULL sentinel. */
    PirAlloc null_alloc;
    memset(&null_alloc, 0, sizeof(null_alloc));
    PIR_VEC_PUSH(&it->allocs, null_alloc);

    /* Allocate 1-byte function objects first so relocs can reference them. */
    it->func_allocs = (uint32_t *)calloc(mod->funcs.len + 1u, sizeof(uint32_t));
    if (!it->func_allocs) abort();
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *fn = &mod->funcs.data[i];
        if (fn->linkage == PIR_LINK_EXTERN && fn->is_weak_extern) {
            it->func_allocs[i] = 0u;
            continue;
        }
        uint32_t aid = pir_interp_alloc_new(it, 1u, 16u, true, false, true);
        if (aid == 0u) return false;
        it->allocs.data[aid].is_func = true;
        it->allocs.data[aid].func_id = i;
        it->func_allocs[i] = aid;
    }

    /* Pass 1: allocate storage for every global. */
    it->global_allocs = (uint32_t *)calloc(mod->globals.len + 1u, sizeof(uint32_t));
    if (!it->global_allocs) abort();
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (g->linkage == PIR_LINK_EXTERN && g->is_weak_extern) {
            it->global_allocs[i] = 0u;
            continue;
        }
        size_t sz = compute_global_size(g, it->ptr_bytes);
        uint32_t al = g->align;
        if (al == 0u) {
            if (g->has_type && (g->type.kind == PIR_TYPE_SCALAR || g->type.kind == PIR_TYPE_VECTOR)) {
                size_t nat = type_byte_size(g->type, it->ptr_bytes);
                al = (nat > 0u) ? (uint32_t)nat : 1u;
            } else {
                al = 1u;
            }
        }
        uint32_t aid = pir_interp_alloc_new(it, sz, al, false, false, true);
        if (aid == 0u) return false;
        it->global_allocs[i] = aid;
    }

    /* Pass 2: populate global initializers and mark `data` segments readonly. */
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        uint32_t aid = it->global_allocs[i];
        if (aid == 0u) continue;
        PirPtr base = { aid, 0 };
        if (g->has_type && g->type.kind == PIR_TYPE_VECTOR && g->is_braced && !g->is_zeroinit) {
            PirScalarType elem = pir_vec_elem_scalar(g->type.u.vec);
            size_t esz = pir_scalar_bits(elem, it->ptr_bytes) / 8u;
            size_t total_sz = type_byte_size(g->type, it->ptr_bytes);
            size_t off = 0u;
            for (uint32_t k = 0u; k < g->item_count && off + esz <= total_sz; ++k) {
                const PirGlobalItem *gi = &g->items[k];
                PirPtr dst = { aid, (int64_t)off };
                uint8_t tmp[8];
                if (gi->kind == PIR_GITEM_INT && esz <= 8u) {
                    if (pir_scalar_is_float(elem)) {
                        uint64_t fb = pir_gitem_float_bits(gi, elem);
                        memcpy(tmp, &fb, esz);
                        if (interp_is_be(it)) bswap_inplace(tmp, esz);
                        pir_interp_mem_write(it, dst, tmp, esz, 1u);
                    } else {
                        uint64_t x = gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo;
                        memcpy(tmp, &x, esz);
                        if (interp_is_be(it) && esz > 1u) bswap_inplace(tmp, esz);
                        pir_interp_mem_write(it, dst, tmp, esz, 1u);
                    }
                } else if (gi->kind == PIR_GITEM_FLOAT && esz <= 8u) {
                    uint64_t fb = pir_gitem_float_bits(gi, elem);
                    memcpy(tmp, &fb, esz);
                    if (interp_is_be(it)) bswap_inplace(tmp, esz);
                    pir_interp_mem_write(it, dst, tmp, esz, 1u);
                }
                off += esz;
            }
        } else if (g->has_type && g->type.kind == PIR_TYPE_SCALAR && !g->is_zeroinit && g->item_count == 1u) {
            const PirGlobalItem *gi = &g->items[0];
            size_t sz = type_byte_size(g->type, it->ptr_bytes);
            uint8_t tmp[8];
            if (gi->kind == PIR_GITEM_INT) {
                uint64_t x = gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo;
                if (g->type.u.scalar == PIR_SCALAR_PTR) {
                    pir_interp_mem_write_ptr(it, base, pir_interp_int_to_ptr(it, x), 1u);
                } else if (pir_scalar_is_float(g->type.u.scalar)) {
                    uint64_t fb = pir_gitem_float_bits(gi, g->type.u.scalar);
                    memcpy(tmp, &fb, sz);
                    if (interp_is_be(it)) bswap_inplace(tmp, sz);
                    pir_interp_mem_write(it, base, tmp, sz, 1u);
                } else {
                    if (!interp_write_int_gitem(it, base, gi, sz)) return false;
                }
            } else if (gi->kind == PIR_GITEM_FLOAT) {
                if (sz <= sizeof(tmp)) {
                    uint64_t fb = pir_gitem_float_bits(gi, g->type.u.scalar);
                    memcpy(tmp, &fb, sz);
                    if (interp_is_be(it)) bswap_inplace(tmp, sz);
                    pir_interp_mem_write(it, base, tmp, sz, 1u);
                } else {
                    pir_interp_fail(it, PIR_INTERP_ERR, "invalid scalar float global size %zu", sz);
                    return false;
                }
            } else if (gi->kind == PIR_GITEM_RELOC) {
                PirOperand tmp_op;
                memset(&tmp_op, 0, sizeof(tmp_op));
                tmp_op.kind = PIR_OPER_SYM;
                tmp_op.type = pir_type_scalar(PIR_SCALAR_PTR);
                tmp_op.u.sym.name   = gi->sym_name;
                tmp_op.u.sym.offset = gi->sym_offset;
                tmp_op.u.sym.id     = PIR_INVALID_ID;
                CallFrame dummy;
                memset(&dummy, 0, sizeof(dummy));
                PirVal rv = eval_operand(it, &dummy, &tmp_op);
                pir_interp_mem_write_ptr(it, base, rv.ptr, 1u);
            }
        } else if (!g->is_zeroinit) {
            size_t off = 0u;
            for (uint32_t k = 0u; k < g->item_count; ++k) {
                const PirGlobalItem *gi = &g->items[k];
                PirPtr dst = { aid, (int64_t)off };
                switch (gi->kind) {
                    case PIR_GITEM_BYTES:
                        if (gi->len > 0u) {
                            pir_interp_mem_write(it, dst, gi->bytes, (size_t)gi->len, 1u);
                            off += (size_t)gi->len;
                        }
                        break;
                    case PIR_GITEM_ZERO:
                        off += (size_t)(gi->len ? gi->len : 1u);
                        break;
                    case PIR_GITEM_INT: {
                        if (gi->item_scalar == PIR_SCALAR_PTR) {
                            uint64_t x = gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo;
                            pir_interp_mem_write_ptr(it, dst, pir_interp_int_to_ptr(it, x), 1u);
                            off += it->ptr_bytes;
                        } else if (pir_scalar_is_float(gi->item_scalar)) {
                            size_t sz = pir_scalar_bits(gi->item_scalar, it->ptr_bytes) / 8u;
                            uint64_t fb = pir_gitem_float_bits(gi, gi->item_scalar);
                            uint8_t tmp[8];
                            memcpy(tmp, &fb, sz);
                            if (interp_is_be(it)) bswap_inplace(tmp, sz);
                            pir_interp_mem_write(it, dst, tmp, sz, 1u);
                            off += sz;
                        } else if (gi->item_scalar != PIR_SCALAR_VOID) {
                            size_t sz = pir_scalar_bits(gi->item_scalar, it->ptr_bytes) / 8u;
                            if (!interp_write_int_gitem(it, dst, gi, sz)) return false;
                            off += sz;
                        } else {
                            uint8_t b = (uint8_t)(gi->int_neg ? (UINT64_C(0) - gi->int_lo) : gi->int_lo);
                            pir_interp_mem_write(it, dst, &b, 1u, 1u);
                            off += 1u;
                        }
                        break;
                    }
                    case PIR_GITEM_FLOAT: {
                        PirScalarType fsc = pir_scalar_is_float(gi->item_scalar) ? gi->item_scalar : PIR_SCALAR_F64;
                        size_t sz = pir_scalar_bits(fsc, it->ptr_bytes) / 8u;
                        uint64_t fb_val = pir_gitem_float_bits(gi, fsc);
                        uint8_t fb[8];
                        memcpy(fb, &fb_val, sz);
                        if (interp_is_be(it)) bswap_inplace(fb, sz);
                        pir_interp_mem_write(it, dst, fb, sz, 1u);
                        off += sz;
                        break;
                    }
                    case PIR_GITEM_RELOC: {
                        PirOperand tmp;
                        memset(&tmp, 0, sizeof(tmp));
                        tmp.kind = PIR_OPER_SYM;
                        tmp.type = pir_type_scalar(PIR_SCALAR_PTR);
                        tmp.u.sym.name   = gi->sym_name;
                        tmp.u.sym.offset = gi->sym_offset;
                        tmp.u.sym.id     = PIR_INVALID_ID;
                        CallFrame dummy;
                        memset(&dummy, 0, sizeof(dummy));
                        PirVal rv = eval_operand(it, &dummy, &tmp);
                        pir_interp_mem_write_ptr(it, dst, rv.ptr, 1u);
                        off += it->ptr_bytes;
                        break;
                    }
                    case PIR_GITEM_REL32: {
                        PirOperand t_op, b_op;
                        memset(&t_op, 0, sizeof(t_op));
                        memset(&b_op, 0, sizeof(b_op));
                        t_op.kind = PIR_OPER_SYM; t_op.type = pir_type_scalar(PIR_SCALAR_PTR);
                        t_op.u.sym.name = gi->sym_name; t_op.u.sym.offset = gi->sym_offset; t_op.u.sym.id = PIR_INVALID_ID;
                        b_op.kind = PIR_OPER_SYM; b_op.type = pir_type_scalar(PIR_SCALAR_PTR);
                        b_op.u.sym.name = gi->rel_base; b_op.u.sym.offset = 0; b_op.u.sym.id = PIR_INVALID_ID;
                        CallFrame dummy;
                        memset(&dummy, 0, sizeof(dummy));
                        PirVal tv = eval_operand(it, &dummy, &t_op);
                        PirVal bv = eval_operand(it, &dummy, &b_op);
                        uint64_t ta = pir_interp_ptr_to_int(it, tv.ptr);
                        uint64_t ba = pir_interp_ptr_to_int(it, bv.ptr);
                        uint32_t diff = (uint32_t)(ta - ba);
                        uint8_t buf[4];
                        memcpy(buf, &diff, 4u);
                        if (interp_is_be(it)) bswap_inplace(buf, 4u);
                        pir_interp_mem_write(it, dst, buf, 4u, 1u);
                        off += 4u;
                        break;
                    }
                }
            }
        }
        if (g->seg == PIR_GSEG_RODATA) {
            it->allocs.data[aid].readonly = true;
        }
    }
    return it->status == PIR_INTERP_OK;
}

static void pir_interp_run_atexit(PirInterp *it) {
    if (it->running_atexit) return;
    it->running_atexit = true;
    bool orig_exited = it->exited;
    uint32_t ran = 0u;
    while (it->atexit_len > 0u && it->status == PIR_INTERP_OK && ran < 1024u) {
        ++ran;
        PirFuncId fid = it->atexit_fns[--it->atexit_len];
        it->exited = false;
        exec_function(it, fid, NULL, NULL, 0u, NULL, 0u);
        if (it->unwinding && it->status == PIR_INTERP_OK) {
            pir_interp_fail(it, PIR_INTERP_TRAP, "unhandled exception escaped atexit handler");
            break;
        }
        if (it->exited) {
            orig_exited = true;
            break;
        }
    }
    it->exited = orig_exited;
    it->running_atexit = false;
}

PirInterpStatus pir_interp_run(const PirModule *mod, const PirTargetSpec *target,
                               int *out_exit_code) {
    PirInterp it;
    memset(&it, 0, sizeof(it));
    it.mod       = mod;
    it.target    = target;
    it.ptr_bytes = target ? target->ptr_bytes : 8u;
    it.next_addr = (it.ptr_bytes == 2u) ? 0x0200ULL : 0x10000000ULL;
    it.status    = PIR_INTERP_OK;

    PirFuncId main_id = PIR_INVALID_ID;
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        if (strcmp(mod->funcs.data[i].name, "main") == 0 && mod->funcs.data[i].is_defined) {
            main_id = i;
            break;
        }
    }
    if (main_id == PIR_INVALID_ID) {
        fprintf(stderr, "pir-interp: error: no defined '@main' function\n");
        return PIR_INTERP_ERR;
    }

    if (init_globals(&it)) {
        PirVal main_rets[8];
        memset(main_rets, 0, sizeof(main_rets));
        const PirFunction *mfn = &mod->funcs.data[main_id];
        uint32_t mrc = pir_fn_ret_count(mfn);
        uint32_t main_cap = (mrc > 8u) ? 8u : ((mrc > 0u) ? mrc : 1u);
        bool main_hidden_ret = (mfn->cabi_ret.kind != PIR_CABI_RET_NONE && mfn->param_count >= 1u) ||
                               (mrc == 0u &&
                                mfn->param_count == 1u &&
                                mfn->params[0].type.kind == PIR_TYPE_SCALAR &&
                                mfn->params[0].type.u.scalar == PIR_SCALAR_PTR);
        if (mfn->naked_asm != NULL) {
            pir_interp_fail(&it, PIR_INTERP_ERR, "cannot interpret naked assembly function '@%s'",
                            mfn->name);
        } else if (main_hidden_ret) {
            uint64_t rbuf_sz = 16u;
            if (mfn->cabi_ret.agg_size > rbuf_sz) rbuf_sz = mfn->cabi_ret.agg_size;
            uint32_t rbuf_al = (target && target->ptr_bytes == 2u) ? 2u : 16u;
            if (mfn->cabi_ret.agg_align > rbuf_al) rbuf_al = mfn->cabi_ret.agg_align;
            uint32_t rbuf_aid = pir_interp_alloc_new(&it, rbuf_sz, rbuf_al, false, false, false);
            PirVal arg0;
            memset(&arg0, 0, sizeof(arg0));
            arg0.ty = pir_type_scalar(PIR_SCALAR_PTR);
            arg0.ptr.alloc_id = rbuf_aid;
            arg0.ptr.offset   = 0;
            exec_function(&it, main_id, &arg0, NULL, 1u, main_rets, main_cap);
            if (it.unwinding && it.status == PIR_INTERP_OK) {
                pir_interp_fail(&it, PIR_INTERP_TRAP, "unhandled exception escaped @main");
            }
            if (it.status == PIR_INTERP_OK && !it.exited) {
                uint32_t ec32 = 0u;
                int64_t read_off = 0;
                if (target && target->is_big_endian) {
                    /* On big-endian targets, find the highest initialized byte in the hidden return buffer
                     * so i64 (8B) reads low 32 bits at offset 4 and i128 (16B) reads low 32 bits at offset 12. */
                    const PirAlloc *ra = &it.allocs.data[rbuf_aid];
                    size_t written = 0u;
                    for (size_t k = ra->size; k > 0u; --k) {
                        if (ra->init_bits[k - 1u]) { written = k; break; }
                    }
                    if (written >= 4u) read_off = (int64_t)(written - 4u);
                }
                PirPtr rp = { rbuf_aid, read_off };
                pir_interp_mem_read(&it, rp, &ec32, 4u, 1u);
                if (target && target->is_big_endian) bswap_inplace((uint8_t *)&ec32, 4u);
                it.exit_code = (int)(int32_t)ec32;
            }
        } else {
            exec_function(&it, main_id, NULL, NULL, 0u, main_rets, main_cap);
            if (it.unwinding && it.status == PIR_INTERP_OK) {
                pir_interp_fail(&it, PIR_INTERP_TRAP, "unhandled exception escaped @main");
            }
            if (it.status == PIR_INTERP_OK && !it.exited) {
                if (mrc >= 2u) {
                    uint32_t n = (mrc > 8u) ? 8u : mrc;
                    bool be = (target && target->is_big_endian);
                    PirType r0_ty = pir_fn_ret_type(mfn, 0u);
                    if (r0_ty.kind == PIR_TYPE_SCALAR && r0_ty.u.scalar == PIR_SCALAR_I16) {
                        uint32_t lo_idx = be ? (n - 1u) : 0u;
                        uint32_t hi_idx = be ? (n - 2u) : 1u;
                        if (interp_require_init(&it, &main_rets[lo_idx]) &&
                            interp_require_init(&it, &main_rets[hi_idx])) {
                            uint32_t lo16 = (uint16_t)pir_val_get_u64(&main_rets[lo_idx]);
                            uint32_t hi16 = (uint16_t)pir_val_get_u64(&main_rets[hi_idx]);
                            it.exit_code = (int)(int32_t)(lo16 | (hi16 << 16u));
                        }
                    } else {
                        uint32_t lo_idx = be ? (n - 1u) : 0u;
                        if (interp_require_init(&it, &main_rets[lo_idx])) {
                            it.exit_code = (int)(int32_t)pir_val_get_u64(&main_rets[lo_idx]);
                        }
                    }
                } else if (mfn->ret_type.kind == PIR_TYPE_SCALAR && mfn->ret_type.u.scalar != PIR_SCALAR_VOID) {
                    if (interp_require_init(&it, &main_rets[0])) {
                        it.exit_code = (int)(int32_t)pir_val_get_u64(&main_rets[0]);
                    }
                } else {
                    it.exit_code = 0;
                }
            }
        }
        if (it.status == PIR_INTERP_OK) {
            pir_interp_run_atexit(&it);
        }
    }

    if (it.status == PIR_INTERP_TRAP) {
        fprintf(stderr, "pir-interp: trap: %s\n", it.err_msg);
    } else if (it.status == PIR_INTERP_UB) {
        fprintf(stderr, "pir-interp: ub: %s\n", it.err_msg);
    } else if (it.status == PIR_INTERP_ERR) {
        fprintf(stderr, "pir-interp: error: %s\n", it.err_msg);
    }

    if (out_exit_code) {
        *out_exit_code = it.exit_code;
    }

    pir_interp_shims_cleanup();
    for (uint32_t i = 0u; i < it.allocs.len; ++i) {
        free(it.allocs.data[i].bytes);
        free(it.allocs.data[i].init_bits);
        PIR_VEC_FREE(&it.allocs.data[i].ptr_tags);
    }
    PIR_VEC_FREE(&it.allocs);
    free(it.global_allocs);
    free(it.func_allocs);
    free(it.atexit_fns);
    return it.status;
}
