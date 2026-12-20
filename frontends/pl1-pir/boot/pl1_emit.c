/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pl1boot PIR v1.0.0 HIR emitter.
 * Emits --verify-hir clean PIR HIR using the uniform PL/I calling convention
 *   (ptr %__env, ptr %__args, ptr %__descs, i32 %__nargs) : void, cc "internal"
 * matching Multics PL/I's std_call / std_entry / param_ptr ABI.
 */
#include "pl1boot.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================= */
/* Dynamic Output String Buffer                                              */
/* ========================================================================= */

typedef struct StrBuf {
    char  *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_init(StrBuf *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = sb->cap = 0;
}

static void sb_reserve(StrBuf *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return;
    size_t nc = sb->cap ? sb->cap * 2 : 4096;
    while (nc < sb->len + extra + 1) nc *= 2;
    char *nd = (char *)realloc(sb->data, nc);
    if (!nd) { fprintf(stderr, "pl1boot: out of memory\n"); exit(1); }
    sb->data = nd;
    sb->cap = nc;
}

static void sb_append(StrBuf *sb, const char *s, size_t n) {
    sb_reserve(sb, n);
    if (n > 0) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_printf(StrBuf *sb, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) {
        sb_append(sb, tmp, (size_t)n);
    } else {
        char *big = (char *)malloc((size_t)n + 1);
        if (!big) exit(1);
        va_start(ap, fmt);
        vsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        sb_append(sb, big, (size_t)n);
        free(big);
    }
}

/* ========================================================================= */
/* Emitter Context                                                           */
/* ========================================================================= */

typedef struct DeclSet {
    const char **names;
    int32_t      len;
    int32_t      cap;
} DeclSet;

static bool declset_add(Arena *a, DeclSet *ds, const char *name) {
    for (int32_t i = 0; i < ds->len; i++) {
        if (strcmp(ds->names[i], name) == 0) return false;
    }
    if (ds->len >= ds->cap) {
        int32_t nc = ds->cap ? ds->cap * 2 : 64;
        const char **nn = (const char **)arena_alloc(a, (size_t)nc * sizeof(const char *));
        if (ds->len > 0) memcpy(nn, ds->names, (size_t)ds->len * sizeof(const char *));
        ds->names = nn;
        ds->cap = nc;
    }
    ds->names[ds->len++] = name;
    return true;
}

typedef struct LocalSlot {
    Sym    *sym;
    int32_t ptr_reg;    /* alloca ptr for SC_AUTO, or alloca(ptr) slot holding arg ptr for SC_PARAM */
    int32_t desc_reg;   /* alloca(i64) slot holding descriptor/length for SC_PARAM */
    int32_t dyn_ptr_reg;/* for auto with non-const size */
} LocalSlot;

typedef struct LoopCtx {
    const char *label_name;
    int32_t     break_lbl;
} LoopCtx;

typedef struct Emitter {
    Pl1Compiler *cc;
    Arena       *a;
    StrBuf       header;     /* .data / .rodata / .proc extern */
    StrBuf       procs;      /* completed .proc definitions */
    StrBuf       entry_buf;  /* current proc's hoisted entry allocas */
    StrBuf       body_buf;   /* current proc's instructions */
    DeclSet      extern_procs;
    DeclSet      extern_globals;
    DeclSet      defined_procs;
    DeclSet      defined_globals;
    int32_t      next_reg;
    int32_t      next_lbl;
    int32_t      next_str;
    int32_t      next_stat;
    bool         block_terminated;
    /* Current proc state */
    Scope       *cur_proc_scope;
    Scope       *cur_scope;
    int32_t      frame_reg;      /* ptr to display frame (or -1) */
    int32_t      ret_ptr_slot;   /* alloca ptr holding return slot ptr */
    int32_t      ret_desc_slot;  /* alloca i64 holding return slot desc */
    Type        *cur_ret_ty;     /* active entry's return type */
    int32_t      catch_lbl;      /* landing pad block ID for nonlocal goto */
    int32_t      dispatch_lbl;   /* label switch block ID for nonlocal goto */
    int32_t      dispatch_id_slot;/* alloca i32 holding target label_id */
    int32_t      exn_temp_slot;  /* alloca ptr for caught exn */
    LocalSlot   *locals;
    int32_t      nlocals;
    int32_t      cap_locals;
    LoopCtx      loops[32];
    int32_t      nloops;
    /* Label map for current proc */
    struct {
        const char *name;
        bool        has_sub;
        int64_t     sub_val;
        int32_t     pir_lbl;
        int32_t     label_id;
    } lbl_map[512];
    int32_t      nlbl_map;
} Emitter;

typedef enum ValKind {
    VK_NONE = 0,
    VK_I32,
    VK_I64,
    VK_F32,
    VK_F64,
    VK_PTR,
    VK_BIT,
    VK_CHAR,
    VK_AGG,
    VK_LABEL,
    VK_ENTRY
} ValKind;

typedef struct RVal {
    ValKind kind;
    int32_t reg;         /* main scalar/ptr SSA register */
    int32_t reg2;        /* secondary reg: bit_off (i64) or env_ptr (ptr) or label_id (i32) */
    int32_t len_reg;     /* dynamic length (i64) for VK_BIT / VK_CHAR, or -1 */
    int64_t const_len;   /* constant bit/char length when len_reg < 0 */
    int64_t const_off;   /* constant bit offset when reg2 < 0 */
    Type   *ty;
} RVal;

typedef struct LVal {
    int32_t ptr_reg;     /* SSA ptr register */
    int32_t bit_off_reg; /* SSA i64 bit offset, or -1 if const */
    int64_t bit_off;
    int32_t len_reg;     /* SSA i64 len (chars or bits), or -1 if const */
    int64_t const_len;
    Type   *ty;
    bool    is_varying;
    bool    is_substr;
    bool    is_string_pv;
    bool    is_unspec_pv;
    Sym    *sym;
} LVal;

static int32_t fresh_reg(Emitter *em) { return ++em->next_reg; }
static int32_t fresh_lbl(Emitter *em) { return ++em->next_lbl; }

static void emit_label(Emitter *em, int32_t lbl) {
    if (!em->block_terminated) {
        sb_printf(&em->body_buf, "    jmp L%d\n", lbl);
    }
    sb_printf(&em->body_buf, "L%d:\n", lbl);
    em->block_terminated = false;
}

static void emit_dead_block_if_needed(Emitter *em) {
    if (em->block_terminated) {
        int32_t dead = fresh_lbl(em);
        sb_printf(&em->body_buf, "L%d:\n", dead);
        em->block_terminated = false;
    }
}

static int32_t hoist_alloca_bytes(Emitter *em, int64_t nbytes, int64_t align) {
    if (nbytes <= 0) nbytes = 8;
    if (align <= 0) align = 8;
    int32_t r = fresh_reg(em);
    sb_printf(&em->entry_buf, "    %%v%d = alloca array(%lld, i8), align %lld\n",
              r, (long long)nbytes, (long long)align);
    return r;
}

static int32_t hoist_alloca_scalar(Emitter *em, const char *ty, int64_t align) {
    int32_t r = fresh_reg(em);
    sb_printf(&em->entry_buf, "    %%v%d = alloca %s, align %lld\n", r, ty, (long long)align);
    return r;
}

static int32_t emit_const_i32(Emitter *em, int32_t v) {
    int32_t r = fresh_reg(em);
    sb_printf(&em->body_buf, "    %%v%d = const.i32 %d\n", r, v);
    return r;
}

static int32_t emit_const_i64(Emitter *em, int64_t v) {
    int32_t r = fresh_reg(em);
    sb_printf(&em->body_buf, "    %%v%d = const.i64 %lld\n", r, (long long)v);
    return r;
}

static int32_t emit_const_f64(Emitter *em, double v) {
    int32_t r = fresh_reg(em);
    char buf[64];
    snprintf(buf, sizeof(buf), "%.17g", v);
    if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E')) {
        strncat(buf, ".0", sizeof(buf) - strlen(buf) - 1);
    }
    sb_printf(&em->body_buf, "    %%v%d = const.f64 %s\n", r, buf);
    return r;
}

static int32_t emit_const_null(Emitter *em) {
    int32_t r = fresh_reg(em);
    sb_printf(&em->body_buf, "    %%v%d = const.ptr null\n", r);
    return r;
}

/* Emit a byte blob in .rodata and return its symbol name */
static const char *emit_rodata_bytes(Emitter *em, const uint8_t *data, size_t len, int64_t align) {
    int32_t id = em->next_str++;
    char nm[64];
    snprintf(nm, sizeof(nm), "__pl1_ro_%d", id);
    char *sym = arena_strdup(em->a, nm, strlen(nm));
    sb_printf(&em->header, ".rodata @%s, align %lld\n", sym, (long long)align);
    if (len == 0) {
        sb_printf(&em->header, "    .zero 4\n");
    } else {
        for (size_t off = 0; off < len; off += 16) {
            sb_printf(&em->header, "    .i8 ");
            size_t end = off + 16 < len ? off + 16 : len;
            for (size_t k = off; k < end; k++) {
                if (k > off) sb_printf(&em->header, ", ");
                sb_printf(&em->header, "%u", (unsigned)data[k]);
            }
            sb_printf(&em->header, "\n");
        }
    }
    sb_printf(&em->header, ".enddata\n");
    return sym;
}

/* Pack '0'/'1' bit string literal into MSB-first bytes in .rodata */
static const char *emit_rodata_bits(Emitter *em, const char *bits, size_t nbits) {
    size_t nbytes = (nbits + 7) / 8;
    if (nbytes == 0) nbytes = 1;
    uint8_t *buf = (uint8_t *)calloc(1, nbytes);
    if (!buf) exit(1);
    for (size_t i = 0; i < nbits; i++) {
        if (bits[i] == '1') {
            buf[i >> 3] = (uint8_t)(buf[i >> 3] | (uint8_t)(1u << (7 - (i & 7))));
        }
    }
    const char *sym = emit_rodata_bytes(em, buf, nbytes, 4);
    free(buf);
    return sym;
}

static void declare_extern_pl1_proc(Emitter *em, const char *mangled) {
    for (int32_t i = 0; i < em->defined_procs.len; i++) {
        if (strcmp(em->defined_procs.names[i], mangled) == 0) return;
    }
    if (declset_add(em->a, &em->extern_procs, mangled)) {
        sb_printf(&em->header,
                  ".proc extern @%s (%%__env: ptr, %%__args: ptr, %%__descs: ptr, %%__nargs: i32) : void, cc \"internal\"\n",
                  mangled);
    }
}

static void declare_extern_global(Emitter *em, const char *mangled) {
    for (int32_t i = 0; i < em->defined_globals.len; i++) {
        if (strcmp(em->defined_globals.names[i], mangled) == 0) return;
    }
    if (declset_add(em->a, &em->extern_globals, mangled)) {
        sb_printf(&em->header, ".data extern @%s\n", mangled);
    }
}

static void emit_runtime_externs(Emitter *em) {
    sb_printf(&em->header,
        ".sig @__pl1_sig (ptr, ptr, ptr, i32) : void, cc \"internal\"\n"
        ".proc extern @__pl1_rt_init_args (%%a: i32 signext, %%b: ptr) : void, cc \"c\"\n"
        ".proc extern @__pl1_rt_fini () : void, cc \"c\"\n"
        ".proc extern @__pl1_host_argc () : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_host_argv (%%a: i32 signext, %%b: ptr, %%c: i32 signext) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_host_read_file (%%a: ptr, %%b: i32 signext, %%c: ptr) : ptr, cc \"c\"\n"
        ".proc extern @__pl1_host_add_incdir (%%a: ptr, %%b: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_host_find_include (%%a: ptr, %%b: i32 signext, %%c: ptr, %%d: i32 signext, %%e: ptr, %%f: ptr) : ptr, cc \"c\"\n"
        ".proc extern @__pl1_host_open_out (%%a: ptr, %%b: i32 signext) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_host_write_out (%%a: ptr, %%b: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_host_close_out () : void, cc \"c\"\n"
        ".proc extern @__pl1_host_stderr (%%a: ptr, %%b: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_host_stdout (%%a: ptr, %%b: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_host_exit (%%a: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_clock () : i64, cc \"c\"\n"
        ".proc extern @__pl1_alloc (%%a: i64) : ptr, cc \"c\"\n"
        ".proc extern @__pl1_free (%%a: ptr) : void, cc \"c\"\n"
        ".proc extern @__pl1_area_create () : ptr, cc \"c\"\n"
        ".proc extern @__pl1_area_alloc (%%a: ptr, %%b: i64) : ptr, cc \"c\"\n"
        ".proc extern @__pl1_area_release (%%a: ptr) : void, cc \"c\"\n"
        ".proc extern @__pl1_area_empty (%%a: ptr, %%b: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_bit_get (%%a: ptr, %%b: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_bit_set (%%a: ptr, %%b: i64, %%c: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_bit_copy (%%a: ptr, %%b: i64, %%c: i64, %%d: ptr, %%e: i64, %%f: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_bit_and (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64, %%e: i64, %%f: ptr, %%g: i64, %%h: i64) : i64, cc \"c\"\n"
        ".proc extern @__pl1_bit_or (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64, %%e: i64, %%f: ptr, %%g: i64, %%h: i64) : i64, cc \"c\"\n"
        ".proc extern @__pl1_bit_xor (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64, %%e: i64, %%f: ptr, %%g: i64, %%h: i64) : i64, cc \"c\"\n"
        ".proc extern @__pl1_bit_not (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64, %%e: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_bit_bool (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64, %%e: i64, %%f: ptr, %%g: i64, %%h: i64, %%i: ptr, %%j: i64) : i64, cc \"c\"\n"
        ".proc extern @__pl1_bit_cmp (%%a: ptr, %%b: i64, %%c: i64, %%d: ptr, %%e: i64, %%f: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_bit_any (%%a: ptr, %%b: i64, %%c: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_bit_to_u64 (%%a: ptr, %%b: i64, %%c: i64) : i64, cc \"c\"\n"
        ".proc extern @__pl1_u64_to_bit (%%a: ptr, %%b: i64, %%c: i64, %%d: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_bit_index (%%a: ptr, %%b: i64, %%c: i64, %%d: ptr, %%e: i64, %%f: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_bit_reverse (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64, %%e: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_bit_concat (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64, %%e: i64, %%f: ptr, %%g: i64, %%h: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_char_copy_pad (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_char_cmp (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_index (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_verify (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_search (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_index_rev (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_verify_rev (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_search_rev (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_ltrim_off (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_rtrim_len (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_translate (%%a: ptr, %%b: ptr, %%c: i64, %%d: ptr, %%e: i64, %%f: ptr, %%g: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_char_reverse (%%a: ptr, %%b: ptr, %%c: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_char_repeat (%%a: ptr, %%b: i64, %%c: ptr, %%d: i64, %%e: i64) : i64, cc \"c\"\n"
        ".proc extern @__pl1_i64_to_char (%%a: i64, %%b: ptr, %%c: i32 signext) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_i64_to_char_fixed (%%a: i64, %%b: ptr, %%c: i32 signext) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_to_i64 (%%a: ptr, %%b: i64) : i64, cc \"c\"\n"
        ".proc extern @__pl1_f64_to_char (%%a: f64, %%b: ptr, %%c: i32 signext) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_char_to_f64 (%%a: ptr, %%b: i64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_mod_i64 (%%a: i64, %%b: i64) : i64, cc \"c\"\n"
        ".proc extern @__pl1_mod_f64 (%%a: f64, %%b: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_pow_i64 (%%a: i64, %%b: i64) : i64, cc \"c\"\n"
        ".proc extern @__pl1_pow_f64 (%%a: f64, %%b: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_sin (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_cos (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_tan (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_sind (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_cosd (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_tand (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_asin (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_acos (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_atan (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_atan2 (%%a: f64, %%b: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_sqrt (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_exp (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_log (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_log2 (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_log10 (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_ceil (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_floor (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_round (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_trunc (%%a: f64) : f64, cc \"c\"\n"
        ".proc extern @__pl1_put_str (%%a: ptr, %%b: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_put_i64 (%%a: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_put_f64 (%%a: f64) : void, cc \"c\"\n"
        ".proc extern @__pl1_put_bit (%%a: ptr, %%b: i64, %%c: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_put_skip (%%a: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_put_list_sep () : void, cc \"c\"\n"
        ".proc extern @__pl1_put_flush () : void, cc \"c\"\n"
        ".proc extern @__pl1_get_i64 () : i64, cc \"c\"\n"
        ".proc extern @__pl1_get_f64 () : f64, cc \"c\"\n"
        ".proc extern @__pl1_get_str (%%a: ptr, %%b: i64) : i64, cc \"c\"\n"
        ".proc extern @__pl1_make_goto_exn (%%a: ptr, %%b: i32 signext) : ptr, cc \"c\"\n"
        ".proc extern @__pl1_match_goto_exn (%%a: ptr, %%b: ptr) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_trap (%%a: i32 signext, %%b: ptr) : void, cc \"c\"\n"
        ".proc extern @__pl1_char_to_numeric (%%a: ptr, %%b: ptr, %%c: ptr, %%d: ptr, %%e: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_assign_conv (%%a: ptr, %%b: i32 signext, %%c: i64, %%d: ptr, %%e: i32 signext, %%f: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_buf_reset (%%a: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_buf_write (%%a: i32 signext, %%b: ptr, %%c: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_buf_append (%%a: i32 signext, %%b: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_buf_flush_out (%%a: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_buf_emit_data_bytes (%%a: i32 signext, %%b: ptr, %%c: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_map_clear (%%a: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_map_get (%%a: i32 signext, %%b: ptr) : i64, cc \"c\"\n"
        ".proc extern @__pl1_map_set (%%a: i32 signext, %%b: ptr, %%c: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_strset_clear (%%a: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_strset_add (%%a: i32 signext, %%b: ptr, %%c: i32 signext) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_read_u8 (%%a: ptr, %%b: i32 signext) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_read_i32 (%%a: ptr, %%b: i32 signext) : i32, cc \"c\", signext\n"
        ".proc extern @__pl1_read_i64 (%%a: ptr, %%b: i32 signext) : i64, cc \"c\"\n"
        ".proc extern @__pl1_write_u8 (%%a: ptr, %%b: i32 signext, %%c: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_write_i32 (%%a: ptr, %%b: i32 signext, %%c: i32 signext) : void, cc \"c\"\n"
        ".proc extern @__pl1_write_i64 (%%a: ptr, %%b: i32 signext, %%c: i64) : void, cc \"c\"\n"
        ".proc extern @__pl1_write_f32 (%%a: ptr, %%b: i32 signext, %%c: f64) : void, cc \"c\"\n"
        ".proc extern @__pl1_write_f64 (%%a: ptr, %%b: i32 signext, %%c: f64) : void, cc \"c\"\n"
        ".proc extern @__pl1_f64_to_pir (%%a: f64, %%b: ptr, %%c: i32 signext) : i32, cc \"c\", signext\n"
    );
}

/* ========================================================================= */
/* Static / Constant Initializer Byte-Image Builder                          */
/* ========================================================================= */

static void write_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void write_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (i * 8)) & 0xffu);
}

static void write_f32_le(uint8_t *p, float v) {
    uint32_t u = 0;
    memcpy(&u, &v, 4);
    write_u32_le(p, u);
}

static void write_f64_le(uint8_t *p, double v) {
    uint64_t u = 0;
    memcpy(&u, &v, 8);
    write_u64_le(p, u);
}

static void write_bits_msb(uint8_t *buf, int64_t bit_off, int64_t dst_len,
                           const char *bits, size_t src_len) {
    for (int64_t i = 0; i < dst_len; i++) {
        int b = ((size_t)i < src_len && bits[i] == '1') ? 1 : 0;
        int64_t pos = bit_off + i;
        uint8_t mask = (uint8_t)(1u << (7 - (pos & 7)));
        if (b) buf[pos >> 3] = (uint8_t)(buf[pos >> 3] | mask);
        else buf[pos >> 3] = (uint8_t)(buf[pos >> 3] & (uint8_t)(~mask));
    }
}

static bool eval_const_double(Scope *sc, Expr *e, double *out) {
    if (!e) return false;
    if (e->kind == EX_FLOAT) { *out = e->fval; return true; }
    if (e->kind == EX_INT) { *out = (double)e->ival; return true; }
    if (e->kind == EX_PAREN) return eval_const_double(sc, e->lhs, out);
    if (e->kind == EX_UNOP) {
        double v = 0;
        if (!eval_const_double(sc, e->lhs, &v)) return false;
        *out = (e->uop == UOP_NEG) ? -v : v;
        return true;
    }
    int64_t iv = 0;
    if (pl1_eval_const_int(sc, e, &iv)) { *out = (double)iv; return true; }
    return false;
}

static void fill_static_elem(Scope *sc, Type *ty, uint8_t *buf, int64_t buf_sz,
                             int64_t bit_off, Expr *val) {
    if (!val || val->kind == EX_STAR) return;
    int64_t byte_off = bit_off / 8;
    if (byte_off < 0 || byte_off >= buf_sz) return;

    switch (ty->kind) {
        case TY_FIXED_BIN: {
            if (ty->scale != 0) {
                double d = 0.0;
                eval_const_double(sc, val, &d);
                if (byte_off + 8 <= buf_sz) write_f64_le(buf + byte_off, d);
            } else {
                int64_t iv = 0;
                if (!pl1_eval_const_int(sc, val, &iv)) {
                    if (val->kind == EX_BIT) {
                        for (size_t k = 0; k < val->slen; k++) iv = (iv << 1) | (val->sval[k] == '1' ? 1 : 0);
                    }
                }
                if (ty->prec > 31) {
                    if (byte_off + 8 <= buf_sz) write_u64_le(buf + byte_off, (uint64_t)iv);
                } else {
                    if (byte_off + 4 <= buf_sz) write_u32_le(buf + byte_off, (uint32_t)(int32_t)iv);
                }
            }
            break;
        }
        case TY_FIXED_DEC:
        case TY_FLOAT_DEC: {
            double d = 0.0;
            eval_const_double(sc, val, &d);
            if (byte_off + 8 <= buf_sz) write_f64_le(buf + byte_off, d);
            break;
        }
        case TY_FLOAT_BIN: {
            double d = 0.0;
            eval_const_double(sc, val, &d);
            if (ty->prec > 27) {
                if (byte_off + 8 <= buf_sz) write_f64_le(buf + byte_off, d);
            } else {
                if (byte_off + 4 <= buf_sz) write_f32_le(buf + byte_off, (float)d);
            }
            break;
        }
        case TY_BIT: {
            const char *bits = "";
            size_t blen = 0;
            if (val->kind == EX_BIT) {
                bits = val->sval;
                blen = val->slen;
            } else if (val->kind == EX_IDENT) {
                Sym *cs = pl1_scope_lookup(sc, val->sval);
                if (cs && cs->ninit == 1 && cs->init_vals[0]->kind == EX_BIT) {
                    bits = cs->init_vals[0]->sval;
                    blen = cs->init_vals[0]->slen;
                }
            } else if (val->kind == EX_INT) {
                char tmp[65];
                int64_t len = ty->c_len > 64 ? 64 : (ty->c_len > 0 ? ty->c_len : 1);
                for (int64_t i = 0; i < len; i++) {
                    tmp[i] = ((val->ival >> (len - 1 - i)) & 1) ? '1' : '0';
                }
                if (ty->is_varying) {
                    if (byte_off + 4 <= buf_sz) write_u32_le(buf + byte_off, (uint32_t)len);
                    write_bits_msb(buf, (byte_off + 4) * 8, len, tmp, (size_t)len);
                } else {
                    write_bits_msb(buf, bit_off, ty->c_len, tmp, (size_t)len);
                }
                break;
            }
            if (ty->is_varying) {
                int64_t cp = (int64_t)blen < ty->c_len ? (int64_t)blen : ty->c_len;
                if (byte_off + 4 <= buf_sz) write_u32_le(buf + byte_off, (uint32_t)cp);
                write_bits_msb(buf, (byte_off + 4) * 8, cp, bits, (size_t)cp);
            } else {
                write_bits_msb(buf, bit_off, ty->c_len, bits, blen);
            }
            break;
        }
        case TY_CHAR:
        case TY_PICTURE: {
            const char *s = "";
            size_t slen = 0;
            if (val->kind == EX_STR) {
                s = val->sval;
                slen = val->slen;
            } else if (val->kind == EX_IDENT) {
                Sym *cs = pl1_scope_lookup(sc, val->sval);
                if (cs && cs->ninit == 1 && cs->init_vals[0]->kind == EX_STR) {
                    s = cs->init_vals[0]->sval;
                    slen = cs->init_vals[0]->slen;
                }
            }
            if (ty->is_varying) {
                int64_t cp = (int64_t)slen < ty->c_len ? (int64_t)slen : ty->c_len;
                if (byte_off + 4 <= buf_sz) write_u32_le(buf + byte_off, (uint32_t)cp);
                if (cp > 0 && byte_off + 4 + cp <= buf_sz) memcpy(buf + byte_off + 4, s, (size_t)cp);
            } else {
                int64_t dlen = ty->c_len;
                int64_t cp = (int64_t)slen < dlen ? (int64_t)slen : dlen;
                if (cp > 0 && byte_off + cp <= buf_sz) memcpy(buf + byte_off, s, (size_t)cp);
                if (cp < dlen && byte_off + dlen <= buf_sz) memset(buf + byte_off + cp, ' ', (size_t)(dlen - cp));
            }
            break;
        }
        case TY_PTR:
            /* null() -> all zeros, already zero-filled */
            break;
        case TY_UNKNOWN:
        case TY_VOID:
        case TY_OFFSET:
        case TY_AREA:
        case TY_LABEL:
        case TY_ENTRY:
        case TY_FILE:
        case TY_CONDITION:
        case TY_FORMAT:
        case TY_STRUCT:
            break;
    }
}

static void fill_static_sym(Scope *sc, Sym *s, uint8_t *buf, int64_t buf_sz, int64_t base_bit_off) {
    Type *ty = s->ty;
    if (ty->kind == TY_STRUCT) {
        if (ty->ndims > 0) {
            /* Array of structs: recurse per element if field has init */
            int64_t cnt = 1;
            for (int32_t d = 0; d < ty->ndims; d++) {
                int64_t c = ty->dims[d].c_hi - ty->dims[d].c_lo + 1;
                if (c > 0) cnt *= c;
            }
            int64_t elem_stride = ty->dims[ty->ndims - 1].stride_bits;
            for (int64_t e = 0; e < cnt; e++) {
                for (int32_t f = 0; f < ty->nfields; f++) {
                    Sym *fld = ty->fields[f];
                    if (fld->has_init && fld->ninit > 0) {
                        int32_t idx = (int32_t)(e < fld->ninit ? e : fld->ninit - 1);
                        fill_static_elem(sc, fld->ty, buf, buf_sz,
                                         base_bit_off + e * elem_stride + fld->bit_offset,
                                         fld->init_vals[idx]);
                    }
                }
            }
        } else {
            for (int32_t f = 0; f < ty->nfields; f++) {
                Sym *fld = ty->fields[f];
                fill_static_sym(sc, fld, buf, buf_sz, base_bit_off + fld->bit_offset);
            }
        }
        return;
    }

    if (!s->has_init || s->ninit == 0) return;

    if (ty->ndims > 0) {
        int64_t total = 1;
        for (int32_t d = 0; d < ty->ndims; d++) {
            int64_t c = ty->dims[d].c_hi - ty->dims[d].c_lo + 1;
            if (c < 0) c = 0;
            total *= c;
        }
        int64_t elem_stride = ty->dims[ty->ndims - 1].stride_bits;
        int64_t lim = total < s->ninit ? total : s->ninit;
        for (int64_t idx = 0; idx < lim; idx++) {
            fill_static_elem(sc, ty, buf, buf_sz, base_bit_off + idx * elem_stride, s->init_vals[idx]);
        }
    } else {
        fill_static_elem(sc, ty, buf, buf_sz, base_bit_off, s->init_vals[0]);
    }
}

static void emit_internal_static(Emitter *em, Scope *sc, Sym *s) {
    if (s->emitted) return;
    s->emitted = true;
    char nm[128];
    snprintf(nm, sizeof(nm), "__pl1_st_%d_%s", em->next_stat++, s->name);
    s->mangled = arena_strdup(em->a, nm, strlen(nm));
    int64_t sz = s->ty->size_bytes > 0 ? s->ty->size_bytes : 8;
    int64_t al = s->ty->align_bytes > 0 ? s->ty->align_bytes : 4;
    if (al < 4) al = 4;

    uint8_t *buf = (uint8_t *)calloc(1, (size_t)sz);
    if (!buf) exit(1);
    fill_static_sym(sc, s, buf, sz, 0);

    bool all_zero = true;
    for (int64_t i = 0; i < sz; i++) {
        if (buf[i] != 0) { all_zero = false; break; }
    }

    sb_printf(&em->header, ".data @%s, align %lld\n", s->mangled, (long long)al);
    if (all_zero) {
        sb_printf(&em->header, "    .zero %lld\n", (long long)sz);
    } else {
        for (int64_t off = 0; off < sz; off += 16) {
            sb_printf(&em->header, "    .i8 ");
            int64_t end = off + 16 < sz ? off + 16 : sz;
            for (int64_t k = off; k < end; k++) {
                if (k > off) sb_printf(&em->header, ", ");
                sb_printf(&em->header, "%u", (unsigned)buf[k]);
            }
            sb_printf(&em->header, "\n");
        }
    }
    sb_printf(&em->header, ".enddata\n");
    free(buf);
}

/* ========================================================================= */
/* Local Slot Lookup                                                         */
/* ========================================================================= */

static LocalSlot *find_local_slot(Emitter *em, Sym *s) {
    for (int32_t i = 0; i < em->nlocals; i++) {
        if (em->locals[i].sym == s) return &em->locals[i];
    }
    return NULL;
}

static LocalSlot *add_local_slot(Emitter *em, Sym *s) {
    if (em->nlocals >= em->cap_locals) {
        int32_t nc = em->cap_locals ? em->cap_locals * 2 : 64;
        LocalSlot *nl = (LocalSlot *)arena_alloc(em->a, (size_t)nc * sizeof(LocalSlot));
        if (em->nlocals > 0) memcpy(nl, em->locals, (size_t)em->nlocals * sizeof(LocalSlot));
        em->locals = nl;
        em->cap_locals = nc;
    }
    LocalSlot *ls = &em->locals[em->nlocals++];
    memset(ls, 0, sizeof(*ls));
    ls->sym = s;
    ls->ptr_reg = -1;
    ls->desc_reg = -1;
    ls->dyn_ptr_reg = -1;
    return ls;
}

static int32_t emit_frame_for_scope(Emitter *em, Scope *target_proc_sc) {
    if (em->cur_proc_scope == target_proc_sc) {
        if (em->frame_reg >= 0) return em->frame_reg;
        return emit_const_null(em);
    }
    /* First enclosing proc's frame is passed directly in %__env */
    Scope *walk = em->cur_proc_scope->parent ? em->cur_proc_scope->parent->proc_scope : NULL;
    int32_t cur_fr = fresh_reg(em);
    sb_printf(&em->body_buf, "    %%v%d = copy.ptr %%__env\n", cur_fr);
    while (walk && walk != target_proc_sc) {
        int32_t nxt = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.ptr %%v%d, align %d\n",
                  nxt, cur_fr, em->cc->ptr_bytes);
        cur_fr = nxt;
        walk = walk->parent ? walk->parent->proc_scope : NULL;
    }
    return cur_fr;
}

static int32_t lookup_pir_label(Emitter *em, const char *name, bool has_sub, int64_t sub_val, int32_t *out_lid) {
    for (int32_t i = 0; i < em->nlbl_map; i++) {
        if (strcmp(em->lbl_map[i].name, name) == 0 &&
            em->lbl_map[i].has_sub == has_sub &&
            (!has_sub || em->lbl_map[i].sub_val == sub_val)) {
            if (out_lid) *out_lid = em->lbl_map[i].label_id;
            return em->lbl_map[i].pir_lbl;
        }
    }
    int32_t pl = fresh_lbl(em);
    int32_t lid = em->cur_proc_scope->next_label_id++;
    if (em->nlbl_map < 512) {
        em->lbl_map[em->nlbl_map].name = name;
        em->lbl_map[em->nlbl_map].has_sub = has_sub;
        em->lbl_map[em->nlbl_map].sub_val = sub_val;
        em->lbl_map[em->nlbl_map].pir_lbl = pl;
        em->lbl_map[em->nlbl_map].label_id = lid;
        em->nlbl_map++;
    }
    if (out_lid) *out_lid = lid;
    return pl;
}

/* ========================================================================= */
/* Type Coercion Helpers                                                     */
/* ========================================================================= */

static int32_t coerce_to_i64(Emitter *em, RVal v) {
    switch (v.kind) {
        case VK_I64: return v.reg;
        case VK_I32: {
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sext.i64 %%v%d\n", r, v.reg);
            return r;
        }
        case VK_F32: {
            int32_t d = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = fpext.f64 %%v%d\n", d, v.reg);
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = fptosi.i64 %%v%d\n", r, d);
            return r;
        }
        case VK_F64: {
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = fptosi.i64 %%v%d\n", r, v.reg);
            return r;
        }
        case VK_BIT: {
            int32_t off = v.reg2 >= 0 ? v.reg2 : emit_const_i64(em, v.const_off);
            int32_t len = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_bit_to_u64 (%%v%d, %%v%d, %%v%d)\n",
                      r, v.reg, off, len);
            return r;
        }
        case VK_CHAR: {
            int32_t len = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_char_to_i64 (%%v%d, %%v%d)\n",
                      r, v.reg, len);
            return r;
        }
        case VK_PTR: {
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptrtoint.i64 %%v%d\n", r, v.reg);
            return r;
        }
        case VK_NONE:
        case VK_AGG:
        case VK_LABEL:
        case VK_ENTRY:
            return emit_const_i64(em, 0);
    }
    return emit_const_i64(em, 0);
}

static int32_t coerce_to_i32(Emitter *em, RVal v) {
    if (v.kind == VK_I32) return v.reg;
    int32_t r64 = coerce_to_i64(em, v);
    int32_t r = fresh_reg(em);
    sb_printf(&em->body_buf, "    %%v%d = trunc.i32 %%v%d\n", r, r64);
    return r;
}

static int32_t coerce_to_f64(Emitter *em, RVal v) {
    switch (v.kind) {
        case VK_F64: return v.reg;
        case VK_F32: {
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = fpext.f64 %%v%d\n", r, v.reg);
            return r;
        }
        case VK_I32: {
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sitofp.f64 %%v%d\n", r, v.reg);
            return r;
        }
        case VK_I64: {
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sitofp.f64 %%v%d\n", r, v.reg);
            return r;
        }
        case VK_CHAR: {
            int32_t len = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_char_to_f64 (%%v%d, %%v%d)\n",
                      r, v.reg, len);
            return r;
        }
        case VK_NONE:
        case VK_PTR:
        case VK_BIT:
        case VK_AGG:
        case VK_LABEL:
        case VK_ENTRY: {
            int32_t iv = coerce_to_i64(em, v);
            int32_t r = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sitofp.f64 %%v%d\n", r, iv);
            return r;
        }
    }
    return emit_const_f64(em, 0.0);
}

static int32_t coerce_to_bool_i8(Emitter *em, RVal v) {
    if (v.kind == VK_BIT) {
        int32_t off = v.reg2 >= 0 ? v.reg2 : emit_const_i64(em, v.const_off);
        int32_t len = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
        int32_t any = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = call @__pl1_bit_any (%%v%d, %%v%d, %%v%d)\n",
                  any, v.reg, off, len);
        int32_t c = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = cmp_ne.i32 %%v%d, 0\n", c, any);
        return c;
    }
    if (v.kind == VK_F64 || v.kind == VK_F32) {
        int32_t f = coerce_to_f64(em, v);
        int32_t z = emit_const_f64(em, 0.0);
        int32_t c = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = fcmp_one.f64 %%v%d, %%v%d\n", c, f, z);
        return c;
    }
    int32_t iv = coerce_to_i64(em, v);
    int32_t c = fresh_reg(em);
    sb_printf(&em->body_buf, "    %%v%d = cmp_ne.i64 %%v%d, 0\n", c, iv);
    return c;
}

static RVal make_bit1_from_i8(Emitter *em, int32_t cond_i8) {
    int32_t slot = hoist_alloca_bytes(em, 4, 4);
    int32_t c32 = fresh_reg(em);
    sb_printf(&em->body_buf, "    %%v%d = zext.i32 %%v%d\n", c32, cond_i8);
    int32_t z64 = emit_const_i64(em, 0);
    sb_printf(&em->body_buf, "    call @__pl1_bit_set (%%v%d, %%v%d, %%v%d)\n", slot, z64, c32);
    RVal r;
    memset(&r, 0, sizeof(r));
    r.kind = VK_BIT;
    r.reg = slot;
    r.reg2 = -1;
    r.const_off = 0;
    r.len_reg = -1;
    r.const_len = 1;
    return r;
}

static RVal coerce_to_char(Emitter *em, RVal v) {
    if (v.kind == VK_CHAR) return v;
    if (v.kind == VK_BIT) {
        int32_t off = v.reg2 >= 0 ? v.reg2 : emit_const_i64(em, v.const_off);
        int64_t len = v.len_reg < 0 ? v.const_len : 256;
        if (len < 1) len = 1;
        int32_t buf = hoist_alloca_bytes(em, len + 4, 4);
        int32_t lreg = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
        /* Loop: convert each bit to '0' or '1' */
        int32_t iv = hoist_alloca_scalar(em, "i64", 8);
        int32_t z0 = emit_const_i64(em, 0);
        sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", z0, iv);
        int32_t lhdr = fresh_lbl(em), lbody = fresh_lbl(em), ldone = fresh_lbl(em);
        emit_label(em, lhdr);
        int32_t cur_i = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 8\n", cur_i, iv);
        int32_t cmp = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = cmp_lt_s.i64 %%v%d, %%v%d\n", cmp, cur_i, lreg);
        sb_printf(&em->body_buf, "    br %%v%d, L%d, L%d\n", cmp, lbody, ldone);
        em->block_terminated = true;
        emit_label(em, lbody);
        int32_t bo = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", bo, off, cur_i);
        int32_t bv = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = call @__pl1_bit_get (%%v%d, %%v%d)\n", bv, v.reg, bo);
        int32_t ch32 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = add.i32 %%v%d, 48\n", ch32, bv);
        int32_t ch8 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = trunc.i8 %%v%d\n", ch8, ch32);
        int32_t dstp = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", dstp, buf, cur_i);
        sb_printf(&em->body_buf, "    store.i8 %%v%d, %%v%d, align 1\n", ch8, dstp);
        int32_t nx = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 1\n", nx, cur_i);
        sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", nx, iv);
        sb_printf(&em->body_buf, "    jmp L%d\n", lhdr);
        em->block_terminated = true;
        emit_label(em, ldone);
        RVal r;
        memset(&r, 0, sizeof(r));
        r.kind = VK_CHAR;
        r.reg = buf;
        r.len_reg = lreg;
        r.const_len = v.const_len;
        return r;
    }
    if (v.kind == VK_F64 || v.kind == VK_F32) {
        int32_t f = coerce_to_f64(em, v);
        int32_t buf = hoist_alloca_bytes(em, 64, 4);
        int32_t cap = emit_const_i32(em, 64);
        int32_t n32 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = call @__pl1_f64_to_char (%%v%d, %%v%d, %%v%d)\n", n32, f, buf, cap);
        int32_t n64 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = sext.i64 %%v%d\n", n64, n32);
        RVal r;
        memset(&r, 0, sizeof(r));
        r.kind = VK_CHAR;
        r.reg = buf;
        r.len_reg = n64;
        return r;
    }
    int32_t iv = coerce_to_i64(em, v);
    int32_t buf = hoist_alloca_bytes(em, 32, 4);
    int32_t cap = emit_const_i32(em, 32);
    int32_t n32 = fresh_reg(em);
    sb_printf(&em->body_buf, "    %%v%d = call @__pl1_i64_to_char (%%v%d, %%v%d, %%v%d)\n", n32, iv, buf, cap);
    int32_t n64 = fresh_reg(em);
    sb_printf(&em->body_buf, "    %%v%d = sext.i64 %%v%d\n", n64, n32);
    RVal r;
    memset(&r, 0, sizeof(r));
    r.kind = VK_CHAR;
    r.reg = buf;
    r.len_reg = n64;
    return r;
}

static RVal coerce_to_bit(Emitter *em, RVal v, int64_t target_len) {
    if (v.kind == VK_BIT) return v;
    if (v.kind == VK_CHAR) {
        int64_t len = target_len > 0 ? target_len : (v.len_reg < 0 ? v.const_len : 64);
        int32_t buf = hoist_alloca_bytes(em, (len + 7) / 8 + 4, 4);
        int32_t lreg = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
        int32_t iv = hoist_alloca_scalar(em, "i64", 8);
        int32_t z0 = emit_const_i64(em, 0);
        sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", z0, iv);
        int32_t lhdr = fresh_lbl(em), lbody = fresh_lbl(em), ldone = fresh_lbl(em);
        emit_label(em, lhdr);
        int32_t cur_i = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 8\n", cur_i, iv);
        int32_t cmp = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = cmp_lt_s.i64 %%v%d, %%v%d\n", cmp, cur_i, lreg);
        sb_printf(&em->body_buf, "    br %%v%d, L%d, L%d\n", cmp, lbody, ldone);
        em->block_terminated = true;
        emit_label(em, lbody);
        int32_t srcp = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", srcp, v.reg, cur_i);
        int32_t ch8 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.i8 %%v%d, align 1\n", ch8, srcp);
        int32_t is1 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = cmp_eq.i8 %%v%d, 49\n", is1, ch8);
        int32_t b32 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = zext.i32 %%v%d\n", b32, is1);
        sb_printf(&em->body_buf, "    call @__pl1_bit_set (%%v%d, %%v%d, %%v%d)\n", buf, cur_i, b32);
        int32_t nx = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 1\n", nx, cur_i);
        sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", nx, iv);
        sb_printf(&em->body_buf, "    jmp L%d\n", lhdr);
        em->block_terminated = true;
        emit_label(em, ldone);
        RVal r;
        memset(&r, 0, sizeof(r));
        r.kind = VK_BIT;
        r.reg = buf;
        r.reg2 = -1;
        r.len_reg = lreg;
        r.const_len = len;
        return r;
    }
    int64_t blen = target_len > 0 ? target_len : 32;
    int32_t buf = hoist_alloca_bytes(em, (blen + 7) / 8 + 4, 4);
    int32_t iv = coerce_to_i64(em, v);
    int32_t z0 = emit_const_i64(em, 0);
    int32_t lr = emit_const_i64(em, blen);
    sb_printf(&em->body_buf, "    call @__pl1_u64_to_bit (%%v%d, %%v%d, %%v%d, %%v%d)\n",
              buf, z0, lr, iv);
    RVal r;
    memset(&r, 0, sizeof(r));
    r.kind = VK_BIT;
    r.reg = buf;
    r.reg2 = -1;
    r.const_off = 0;
    r.len_reg = -1;
    r.const_len = blen;
    return r;
}

/* Forward declarations */
static RVal emit_expr(Emitter *em, Expr *e);
static LVal emit_lval(Emitter *em, Expr *e);
static void emit_store_lval(Emitter *em, LVal lv, RVal rv);
static RVal emit_load_lval(Emitter *em, LVal lv);
static void emit_stmt(Emitter *em, Stmt *st);

/* ========================================================================= */
/* PL/I Call Helper (Handles invoke vs call for Non-Local GOTO Unwinding!)   */
/* ========================================================================= */

static void emit_pl1_call_direct(Emitter *em, const char *mangled,
                                 int32_t env_reg, int32_t args_reg,
                                 int32_t descs_reg, int32_t nargs_reg) {
    declare_extern_pl1_proc(em, mangled);
    if (em->cur_proc_scope->has_nonlocal_targets) {
        int32_t ok_lbl = fresh_lbl(em);
        sb_printf(&em->body_buf,
                  "    invoke @%s (%%v%d, %%v%d, %%v%d, %%v%d), then L%d, unwind L%d(exn)\n",
                  mangled, env_reg, args_reg, descs_reg, nargs_reg, ok_lbl, em->catch_lbl);
        em->block_terminated = true;
        emit_label(em, ok_lbl);
    } else {
        sb_printf(&em->body_buf,
                  "    call @%s (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                  mangled, env_reg, args_reg, descs_reg, nargs_reg);
    }
}

static void emit_pl1_call_indirect(Emitter *em, int32_t fn_reg,
                                   int32_t env_reg, int32_t args_reg,
                                   int32_t descs_reg, int32_t nargs_reg) {
    if (em->cur_proc_scope->has_nonlocal_targets) {
        int32_t ok_lbl = fresh_lbl(em);
        sb_printf(&em->body_buf,
                  "    invoke_indirect @__pl1_sig, %%v%d(%%v%d, %%v%d, %%v%d, %%v%d), then L%d, unwind L%d(exn)\n",
                  fn_reg, env_reg, args_reg, descs_reg, nargs_reg, ok_lbl, em->catch_lbl);
        em->block_terminated = true;
        emit_label(em, ok_lbl);
    } else {
        sb_printf(&em->body_buf,
                  "    call_indirect @__pl1_sig, %%v%d(%%v%d, %%v%d, %%v%d, %%v%d)\n",
                  fn_reg, env_reg, args_reg, descs_reg, nargs_reg);
    }
}

/* ========================================================================= */
/* LVal Emission                                                             */
/* ========================================================================= */

static bool expr_is_addressable(Emitter *em, Expr *e) {
    if (!e) return false;
    if (e->kind == EX_IDENT) {
        Sym *s = pl1_scope_lookup(em->cur_scope, e->sval);
        if (!s) return false;
        return s->sc != SC_BUILTIN && s->sc != SC_ENTRY_EXT && s->sc != SC_ENTRY_INT &&
               s->sc != SC_LABEL_CONST && s->sc != SC_CONDITION;
    }
    if (e->kind == EX_QUAL || e->kind == EX_PTR_QUAL) return true;
    if (e->kind == EX_CALL) {
        /* Could be array subscript or pseudovariable substr/string/unspec */
        if (e->lhs && e->lhs->kind == EX_IDENT) {
            const char *fn = e->lhs->sval;
            if (str_ieq(fn, "substr") || str_ieq(fn, "string") || str_ieq(fn, "unspec")) return true;
            Sym *s = pl1_scope_lookup(em->cur_scope, fn);
            if (s && s->ty && s->ty->ndims > 0) return true;
            return false;
        }
        return expr_is_addressable(em, e->lhs);
    }
    return false;
}

static LVal emit_sym_lval(Emitter *em, Sym *s) {
    LVal lv;
    memset(&lv, 0, sizeof(lv));
    lv.bit_off_reg = -1;
    lv.len_reg = -1;
    lv.ty = s->ty;
    lv.sym = s;
    lv.is_varying = s->ty && s->ty->is_varying;
    if (s->ty && (s->ty->kind == TY_CHAR || s->ty->kind == TY_BIT || s->ty->kind == TY_PICTURE)) {
        lv.const_len = s->ty->c_len;
    }

    if (s->sc == SC_STATIC_EXT) {
        declare_extern_global(em, s->mangled);
        int32_t r = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = addr @%s\n", r, s->mangled);
        lv.ptr_reg = r;
        return lv;
    }
    if (s->sc == SC_STATIC_INT || s->sc == SC_CONST) {
        emit_internal_static(em, s->owner_scope ? s->owner_scope : em->cur_scope, s);
        int32_t r = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = addr @%s\n", r, s->mangled);
        lv.ptr_reg = r;
        return lv;
    }
    if (s->sc == SC_BASED) {
        if (s->based_ptr) {
            RVal pv = emit_expr(em, s->based_ptr);
            lv.ptr_reg = pv.kind == VK_PTR ? pv.reg : emit_const_null(em);
        } else {
            lv.ptr_reg = emit_const_null(em);
        }
        /* Evaluate dynamic length expression if char(len_expr) / bit(len_expr) */
        if (s->ty && s->ty->len_expr && !s->ty->has_refer && !s->ty->is_star_len) {
            int64_t cv = 0;
            if (!pl1_eval_const_int(em->cur_scope, s->ty->len_expr, &cv)) {
                RVal lr = emit_expr(em, s->ty->len_expr);
                lv.len_reg = coerce_to_i64(em, lr);
            }
        }
        return lv;
    }
    if (s->sc == SC_DEFINED) {
        if (s->defined_ref) {
            LVal base = emit_lval(em, s->defined_ref);
            lv.ptr_reg = base.ptr_reg;
            lv.bit_off = base.bit_off;
            lv.bit_off_reg = base.bit_off_reg;
            if (s->pos_expr) {
                RVal pv = emit_expr(em, s->pos_expr);
                int32_t p64 = coerce_to_i64(em, pv);
                int32_t pm1 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, 1\n", pm1, p64);
                if (s->ty && s->ty->kind == TY_BIT) {
                    int32_t bo = lv.bit_off_reg >= 0 ? lv.bit_off_reg : emit_const_i64(em, lv.bit_off);
                    int32_t nbo = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", nbo, bo, pm1);
                    lv.bit_off_reg = nbo;
                } else {
                    int32_t np = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", np, lv.ptr_reg, pm1);
                    lv.ptr_reg = np;
                }
            }
            return lv;
        }
        lv.ptr_reg = emit_const_null(em);
        return lv;
    }
    if (s->sc == SC_PARAM) {
        int32_t slot_p = -1;
        int32_t slot_d = -1;
        if (s->in_frame && s->owner_scope) {
            int32_t fr = emit_frame_for_scope(em, s->owner_scope->proc_scope);
            int32_t off = emit_const_i64(em, s->byte_offset);
            slot_p = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", slot_p, fr, off);
            int32_t offd = emit_const_i64(em, s->byte_offset + em->cc->ptr_bytes);
            slot_d = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", slot_d, fr, offd);
        } else {
            LocalSlot *ls = find_local_slot(em, s);
            if (ls) { slot_p = ls->ptr_reg; slot_d = ls->desc_reg; }
        }
        if (slot_p >= 0) {
            int32_t p = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.ptr %%v%d, align %d\n", p, slot_p, em->cc->ptr_bytes);
            lv.ptr_reg = p;
        } else {
            lv.ptr_reg = emit_const_null(em);
        }
        if (slot_d >= 0 && s->ty && (s->ty->is_star_len || s->ty->ndims > 0)) {
            int32_t d = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 8\n", d, slot_d);
            if (s->ty->is_star_len) lv.len_reg = d;
        }
        return lv;
    }
    /* SC_AUTO */
    LocalSlot *ls = find_local_slot(em, s);
    if (ls && ls->dyn_ptr_reg >= 0) {
        int32_t p = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.ptr %%v%d, align %d\n", p, ls->dyn_ptr_reg, em->cc->ptr_bytes);
        lv.ptr_reg = p;
        if (s->ty && s->ty->len_expr && !s->ty->is_varying) {
            RVal lr = emit_expr(em, s->ty->len_expr);
            lv.len_reg = coerce_to_i64(em, lr);
        }
        return lv;
    }
    if (s->in_frame && s->owner_scope) {
        int32_t fr = emit_frame_for_scope(em, s->owner_scope->proc_scope);
        int32_t off = emit_const_i64(em, s->byte_offset);
        int32_t p = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", p, fr, off);
        lv.ptr_reg = p;
        return lv;
    }
    if (ls && ls->ptr_reg >= 0) {
        lv.ptr_reg = ls->ptr_reg;
        return lv;
    }
    lv.ptr_reg = hoist_alloca_bytes(em, s->ty && s->ty->size_bytes > 0 ? s->ty->size_bytes : 8, 8);
    return lv;
}

static LVal apply_member_lval(Emitter *em, LVal base, const char *field_name) {
    if (!base.ty || base.ty->kind != TY_STRUCT) return base;
    int64_t rel_bit_off = 0;
    Sym *fld = pl1_resolve_member(em->cur_scope, base.ty, field_name, &rel_bit_off);
    if (!fld) {
        fprintf(stderr, "pl1boot: unknown struct member '%s'\n", field_name);
        return base;
    }
    LVal out = base;
    out.ty = fld->ty;
    out.sym = fld;
    out.is_varying = fld->ty->is_varying;
    out.is_substr = false;
    out.is_string_pv = false;
    out.is_unspec_pv = false;
    out.len_reg = -1;
    out.const_len = (fld->ty->kind == TY_CHAR || fld->ty->kind == TY_BIT || fld->ty->kind == TY_PICTURE)
                    ? fld->ty->c_len : 0;

    if (out.bit_off_reg >= 0) {
        int32_t add_r = emit_const_i64(em, rel_bit_off);
        int32_t nbo = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", nbo, out.bit_off_reg, add_r);
        out.bit_off_reg = nbo;
    } else {
        int64_t total_bits = out.bit_off + rel_bit_off;
        int64_t bytes = total_bits / 8;
        int64_t rem_bits = total_bits % 8;
        if (bytes != 0) {
            int32_t bo = emit_const_i64(em, bytes);
            int32_t np = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", np, out.ptr_reg, bo);
            out.ptr_reg = np;
        }
        out.bit_off = rem_bits;
    }

    /* If this member has a `refer(field)` length (e.g. token.string char(n refer(token.size)))! */
    if (fld->ty->has_refer && fld->ty->refer_expr && (fld->ty->kind == TY_CHAR || fld->ty->kind == TY_BIT)) {
        /* Resolve refer_expr relative to base struct! */
        const char *rfield = NULL;
        if (fld->ty->refer_expr->kind == EX_QUAL) rfield = fld->ty->refer_expr->field;
        else if (fld->ty->refer_expr->kind == EX_IDENT) rfield = fld->ty->refer_expr->sval;
        if (rfield) {
            LVal rlv = apply_member_lval(em, base, rfield);
            RVal rrv = emit_load_lval(em, rlv);
            out.len_reg = coerce_to_i64(em, rrv);
        }
    }
    return out;
}

static LVal apply_subscripts_lval(Emitter *em, LVal base, Expr **args, int32_t nargs) {
    if (!base.ty) return base;
    /* PL/I distributed subscript: `struct_parent(i).field` where a child member carries the dimension */
    if (base.ty->ndims == 0 && base.ty->kind == TY_STRUCT) {
        for (int32_t i = 0; i < base.ty->nfields; i++) {
            Sym *f = base.ty->fields[i];
            if (f->ty && f->ty->ndims > 0) {
                base = apply_member_lval(em, base, f->name);
                break;
            }
        }
    }
    if (!base.ty || base.ty->ndims == 0) return base;
    int32_t nd = base.ty->ndims;
    int32_t used = nargs < nd ? nargs : nd;

    int32_t bit_acc = base.bit_off_reg >= 0 ? base.bit_off_reg : emit_const_i64(em, base.bit_off);
    int64_t byte_acc_const = 0;
    bool all_byte_aligned = (base.bit_off_reg < 0 && (base.bit_off & 7) == 0);
    int32_t byte_off_reg = -1;

    for (int32_t d = 0; d < used; d++) {
        if (args[d]->kind == EX_STAR) {
            /* Star subscript `arr(*)` selects the entire array slice */
            return base;
        }
        DimSpec *ds = &base.ty->dims[d];
        RVal idx_v = emit_expr(em, args[d]);
        int32_t idx64 = coerce_to_i64(em, idx_v);
        int32_t lo64 = emit_const_i64(em, ds->c_lo);
        int32_t rel = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, %%v%d\n", rel, idx64, lo64);

        int64_t stride_bits = ds->stride_bits;
        if (stride_bits == 0) {
            /* Dynamic / star / refer element stride: compute from element size! */
            if (base.ty->kind == TY_BIT && base.ty->len_expr) {
                RVal lr = emit_expr(em, base.ty->len_expr);
                int32_t l64 = coerce_to_i64(em, lr);
                if (base.ty->is_aligned && !base.ty->is_unaligned) {
                    /* round up to 32 bits */
                    int32_t t1 = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 31\n", t1, l64);
                    int32_t t2 = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = and.i64 %%v%d, -32\n", t2, t1);
                    l64 = t2;
                }
                int32_t prod = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, %%v%d\n", prod, rel, l64);
                int32_t nacc = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", nacc, bit_acc, prod);
                bit_acc = nacc;
                all_byte_aligned = false;
                continue;
            }
            stride_bits = base.ty->size_bytes > 0 ? base.ty->size_bytes * 8 : em->cc->ptr_bytes * 8;
        }

        if (all_byte_aligned && (stride_bits & 7) == 0) {
            int32_t sb = emit_const_i64(em, stride_bits / 8);
            int32_t prod = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, %%v%d\n", prod, rel, sb);
            if (byte_off_reg < 0) byte_off_reg = prod;
            else {
                int32_t na = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", na, byte_off_reg, prod);
                byte_off_reg = na;
            }
        } else {
            all_byte_aligned = false;
            int32_t sb = emit_const_i64(em, stride_bits);
            int32_t prod = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, %%v%d\n", prod, rel, sb);
            int32_t na = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", na, bit_acc, prod);
            bit_acc = na;
        }
    }
    (void)byte_acc_const;

    LVal out = base;
    Type *elem_ty = pl1_new_type(em->a, base.ty->kind);
    *elem_ty = *base.ty;
    elem_ty->ndims = nd - used;
    elem_ty->dims = elem_ty->ndims > 0 ? base.ty->dims + used : NULL;
    elem_ty->layout_done = false;
    pl1_compute_layout(em->cc, elem_ty);
    out.ty = elem_ty;

    if (all_byte_aligned && byte_off_reg >= 0) {
        int32_t np = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", np, out.ptr_reg, byte_off_reg);
        out.ptr_reg = np;
    } else if (!all_byte_aligned) {
        out.bit_off_reg = bit_acc;
        out.bit_off = 0;
    }
    /* Recompute dynamic length for auto bit(N) arrays */
    if (out.ty->kind == TY_BIT && out.ty->len_expr && out.len_reg < 0) {
        int64_t cv = 0;
        if (!pl1_eval_const_int(em->cur_scope, out.ty->len_expr, &cv)) {
            RVal lr = emit_expr(em, out.ty->len_expr);
            out.len_reg = coerce_to_i64(em, lr);
        }
    }
    return out;
}

/* Resolve `p -> sym` or `p -> field_of_based_struct` */
static LVal emit_ptr_qual_lval(Emitter *em, Expr *ptr_e, const char *rhs_name) {
    RVal pv = emit_expr(em, ptr_e);
    int32_t preg = pv.kind == VK_PTR ? pv.reg : emit_const_null(em);

    /* Prefer SC_BASED symbol matching rhs_name (avoids colliding with proc/entry of same name, e.g. context.pl1!) */
    Sym *s = NULL;
    for (Scope *sc = em->cur_scope; sc != NULL && !s; sc = sc->parent) {
        for (int32_t i = 0; i < sc->nsyms; i++) {
            if (sc->syms[i]->sc == SC_BASED && str_ieq(sc->syms[i]->name, rhs_name)) {
                s = sc->syms[i];
                break;
            }
        }
    }
    if (!s) {
        Sym *cand = pl1_scope_lookup(em->cur_scope, rhs_name);
        if (cand && cand->sc != SC_ENTRY_EXT && cand->sc != SC_ENTRY_INT && cand->sc != SC_BUILTIN) {
            s = cand;
        }
    }
    if (s) {
        LVal lv;
        memset(&lv, 0, sizeof(lv));
        lv.ptr_reg = preg;
        lv.bit_off_reg = -1;
        lv.len_reg = -1;
        lv.ty = s->ty;
        lv.sym = s;
        lv.is_varying = s->ty && s->ty->is_varying;
        if (s->ty && (s->ty->kind == TY_CHAR || s->ty->kind == TY_BIT || s->ty->kind == TY_PICTURE)) {
            lv.const_len = s->ty->c_len;
        }
        if (s->ty && s->ty->len_expr && !s->ty->has_refer && !s->ty->is_star_len) {
            int64_t cv = 0;
            if (!pl1_eval_const_int(em->cur_scope, s->ty->len_expr, &cv)) {
                RVal lr = emit_expr(em, s->ty->len_expr);
                lv.len_reg = coerce_to_i64(em, lr);
            }
        }
        return lv;
    }

    /* Partial qualification through pointer: `b -> block_type` where `block_type` is a member of a based struct in scope! */
    for (Scope *sc = em->cur_scope; sc != NULL; sc = sc->parent) {
        for (int32_t i = 0; i < sc->nsyms; i++) {
            Sym *cand = sc->syms[i];
            if (cand->sc == SC_BASED && cand->ty && cand->ty->kind == TY_STRUCT) {
                int64_t bo = 0;
                Sym *m = pl1_resolve_member(em->cur_scope, cand->ty, rhs_name, &bo);
                if (m) {
                    LVal base;
                    memset(&base, 0, sizeof(base));
                    base.ptr_reg = preg;
                    base.bit_off_reg = -1;
                    base.len_reg = -1;
                    base.ty = cand->ty;
                    base.sym = cand;
                    return apply_member_lval(em, base, rhs_name);
                }
            }
        }
    }

    fprintf(stderr, "pl1boot: unresolved based reference '-> %s'\n", rhs_name);
    LVal bad;
    memset(&bad, 0, sizeof(bad));
    bad.ptr_reg = preg;
    bad.bit_off_reg = -1;
    bad.len_reg = -1;
    bad.ty = pl1_new_type(em->a, TY_FIXED_BIN);
    return bad;
}

static LVal emit_lval(Emitter *em, Expr *e) {
    if (!e) {
        LVal z; memset(&z, 0, sizeof(z)); z.ptr_reg = emit_const_null(em); z.bit_off_reg = -1; z.len_reg = -1;
        z.ty = pl1_new_type(em->a, TY_FIXED_BIN);
        return z;
    }
    if (e->kind == EX_PAREN) return emit_lval(em, e->lhs);

    if (e->kind == EX_IDENT) {
        Sym *s = pl1_scope_lookup(em->cur_scope, e->sval);
        if (s) return emit_sym_lval(em, s);
        /* Partial qualification of a member of a struct in scope (e.g. `foo` for `1 s, 2 foo`) */
        for (Scope *sc = em->cur_scope; sc != NULL; sc = sc->parent) {
            for (int32_t i = 0; i < sc->nsyms; i++) {
                Sym *cand = sc->syms[i];
                if (cand->ty && cand->ty->kind == TY_STRUCT) {
                    int64_t bo = 0;
                    if (pl1_resolve_member(em->cur_scope, cand->ty, e->sval, &bo)) {
                        LVal base = emit_sym_lval(em, cand);
                        return apply_member_lval(em, base, e->sval);
                    }
                }
            }
        }
        /* Implicit local auto variable */
        Sym *imp = (Sym *)arena_alloc(em->a, sizeof(Sym));
        imp->name = e->sval;
        imp->sc = SC_AUTO;
        imp->ty = pl1_new_type(em->a, TY_FIXED_BIN);
        imp->ty->prec = 17;
        pl1_compute_layout(em->cc, imp->ty);
        imp->owner_scope = em->cur_proc_scope;
        LocalSlot *ls = add_local_slot(em, imp);
        ls->ptr_reg = hoist_alloca_scalar(em, "i32", 4);
        int32_t z = emit_const_i32(em, 0);
        sb_printf(&em->entry_buf, "    store.i32 %%v%d, %%v%d, align 4\n", z, ls->ptr_reg);
        return emit_sym_lval(em, imp);
    }

    if (e->kind == EX_PTR_QUAL) {
        return emit_ptr_qual_lval(em, e->lhs, e->rhs->sval);
    }

    if (e->kind == EX_QUAL) {
        LVal base = emit_lval(em, e->lhs);
        return apply_member_lval(em, base, e->field);
    }

    if (e->kind == EX_CALL) {
        /* Pseudovariables on LHS: substr(...), string(...), unspec(...) */
        if (e->lhs && e->lhs->kind == EX_IDENT) {
            const char *fn = e->lhs->sval;
            if (str_ieq(fn, "substr") && e->nargs >= 2) {
                LVal base = emit_lval(em, e->args[0]);
                RVal pos_v = emit_expr(em, e->args[1]);
                int32_t pos64 = coerce_to_i64(em, pos_v);
                int32_t pm1 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, 1\n", pm1, pos64);

                int32_t base_ptr = base.ptr_reg;
                int32_t base_len_reg = base.len_reg;
                if (base.is_varying) {
                    int32_t l32 = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = load.i32 %%v%d, align 4\n", l32, base.ptr_reg);
                    base_len_reg = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = sext.i64 %%v%d\n", base_len_reg, l32);
                    int32_t c4 = emit_const_i64(em, 4);
                    base_ptr = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", base_ptr, base.ptr_reg, c4);
                }

                LVal out = base;
                out.is_varying = false;
                out.is_substr = true;
                out.ptr_reg = base_ptr;

                if (e->nargs >= 3) {
                    RVal lv = emit_expr(em, e->args[2]);
                    out.len_reg = coerce_to_i64(em, lv);
                } else {
                    int32_t bl = base_len_reg >= 0 ? base_len_reg : emit_const_i64(em, base.const_len);
                    int32_t rem = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, %%v%d\n", rem, bl, pm1);
                    out.len_reg = rem;
                }

                if (base.ty && (base.ty->kind == TY_BIT || base.is_string_pv || base.is_unspec_pv)) {
                    int32_t bo = base.bit_off_reg >= 0 ? base.bit_off_reg : emit_const_i64(em, base.bit_off);
                    int32_t nbo = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", nbo, bo, pm1);
                    out.bit_off_reg = nbo;
                    out.bit_off = 0;
                    out.ty = pl1_new_type(em->a, TY_BIT);
                } else {
                    int32_t np = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", np, base_ptr, pm1);
                    out.ptr_reg = np;
                    out.ty = pl1_new_type(em->a, TY_CHAR);
                }
                return out;
            }
            if (str_ieq(fn, "string") && e->nargs == 1) {
                LVal base = emit_lval(em, e->args[0]);
                LVal out = base;
                out.is_string_pv = true;
                out.is_varying = false;
                if (base.ty && base.ty->is_char_only) {
                    out.ty = pl1_new_type(em->a, TY_CHAR);
                    out.const_len = base.ty->size_bits / 8;
                    out.len_reg = -1;
                } else {
                    out.ty = pl1_new_type(em->a, TY_BIT);
                    out.const_len = base.ty ? base.ty->size_bits : 32;
                    out.len_reg = -1;
                }
                return out;
            }
            if (str_ieq(fn, "unspec") && e->nargs == 1) {
                LVal base = emit_lval(em, e->args[0]);
                LVal out = base;
                out.is_unspec_pv = true;
                out.is_varying = false;
                out.ty = pl1_new_type(em->a, TY_BIT);
                out.const_len = base.ty ? (base.ty->size_bytes > 0 ? base.ty->size_bytes * 8 : base.ty->size_bits) : 32;
                out.len_reg = -1;
                return out;
            }
        }
        /* Array subscript */
        LVal base = emit_lval(em, e->lhs);
        return apply_subscripts_lval(em, base, e->args, e->nargs);
    }

    LVal bad;
    memset(&bad, 0, sizeof(bad));
    bad.ptr_reg = emit_const_null(em);
    bad.bit_off_reg = -1;
    bad.len_reg = -1;
    bad.ty = pl1_new_type(em->a, TY_FIXED_BIN);
    return bad;
}

/* ========================================================================= */
/* Load / Store LVal                                                         */
/* ========================================================================= */

static RVal emit_load_lval(Emitter *em, LVal lv) {
    RVal r;
    memset(&r, 0, sizeof(r));
    r.reg2 = -1;
    r.len_reg = -1;
    r.ty = lv.ty;

    if (!lv.ty) return r;
    if (lv.ty->ndims > 0 || (lv.ty->kind == TY_STRUCT && !lv.is_string_pv && !lv.is_unspec_pv)) {
        r.kind = VK_AGG;
        r.reg = lv.ptr_reg;
        r.const_off = lv.bit_off;
        r.reg2 = lv.bit_off_reg;
        return r;
    }

    switch (lv.ty->kind) {
        case TY_FIXED_BIN:
            if (lv.ty->scale != 0) {
                int32_t v = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = load.f64 %%v%d, align 1\n", v, lv.ptr_reg);
                r.kind = VK_F64;
                r.reg = v;
            } else if (lv.ty->prec > 31) {
                int32_t v = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 1\n", v, lv.ptr_reg);
                r.kind = VK_I64;
                r.reg = v;
            } else {
                int32_t v = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = load.i32 %%v%d, align 1\n", v, lv.ptr_reg);
                r.kind = VK_I32;
                r.reg = v;
            }
            return r;
        case TY_FIXED_DEC:
        case TY_FLOAT_DEC: {
            int32_t v = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.f64 %%v%d, align 1\n", v, lv.ptr_reg);
            r.kind = VK_F64;
            r.reg = v;
            return r;
        }
        case TY_FLOAT_BIN:
            if (lv.ty->prec > 27) {
                int32_t v = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = load.f64 %%v%d, align 1\n", v, lv.ptr_reg);
                r.kind = VK_F64;
                r.reg = v;
            } else {
                int32_t v = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = load.f32 %%v%d, align 1\n", v, lv.ptr_reg);
                r.kind = VK_F32;
                r.reg = v;
            }
            return r;
        case TY_OFFSET:
        case TY_CONDITION: {
            int32_t v = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.i32 %%v%d, align 1\n", v, lv.ptr_reg);
            r.kind = VK_I32;
            r.reg = v;
            return r;
        }
        case TY_PTR:
        case TY_AREA:
        case TY_FILE:
        case TY_FORMAT: {
            int32_t v = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.ptr %%v%d, align 1\n", v, lv.ptr_reg);
            r.kind = VK_PTR;
            r.reg = v;
            return r;
        }
        case TY_LABEL: {
            int32_t fr = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.ptr %%v%d, align 1\n", fr, lv.ptr_reg);
            int32_t cpb = emit_const_i64(em, em->cc->ptr_bytes);
            int32_t p2 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", p2, lv.ptr_reg, cpb);
            int32_t lid = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.i32 %%v%d, align 1\n", lid, p2);
            r.kind = VK_LABEL;
            r.reg = fr;
            r.reg2 = lid;
            return r;
        }
        case TY_ENTRY: {
            int32_t fn = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.ptr %%v%d, align 1\n", fn, lv.ptr_reg);
            int32_t cpb = emit_const_i64(em, em->cc->ptr_bytes);
            int32_t p2 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", p2, lv.ptr_reg, cpb);
            int32_t env = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.ptr %%v%d, align 1\n", env, p2);
            r.kind = VK_ENTRY;
            r.reg = fn;
            r.reg2 = env;
            return r;
        }
        case TY_BIT: {
            r.kind = VK_BIT;
            if (lv.is_varying) {
                int32_t l32 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = load.i32 %%v%d, align 4\n", l32, lv.ptr_reg);
                int32_t l64 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = sext.i64 %%v%d\n", l64, l32);
                int32_t c4 = emit_const_i64(em, 4);
                int32_t dp = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", dp, lv.ptr_reg, c4);
                r.reg = dp;
                r.reg2 = -1;
                r.const_off = 0;
                r.len_reg = l64;
                r.const_len = lv.const_len;
            } else {
                r.reg = lv.ptr_reg;
                r.reg2 = lv.bit_off_reg;
                r.const_off = lv.bit_off;
                r.len_reg = lv.len_reg;
                r.const_len = lv.const_len > 0 ? lv.const_len : lv.ty->c_len;
            }
            return r;
        }
        case TY_CHAR:
        case TY_PICTURE: {
            r.kind = VK_CHAR;
            if (lv.is_varying) {
                int32_t l32 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = load.i32 %%v%d, align 4\n", l32, lv.ptr_reg);
                int32_t l64 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = sext.i64 %%v%d\n", l64, l32);
                int32_t c4 = emit_const_i64(em, 4);
                int32_t dp = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", dp, lv.ptr_reg, c4);
                r.reg = dp;
                r.len_reg = l64;
                r.const_len = lv.const_len;
            } else {
                r.reg = lv.ptr_reg;
                r.len_reg = lv.len_reg;
                r.const_len = lv.const_len > 0 ? lv.const_len : lv.ty->c_len;
            }
            return r;
        }
        case TY_UNKNOWN:
        case TY_VOID:
        case TY_STRUCT:
            return r;
    }
    return r;
}

static void emit_store_lval(Emitter *em, LVal lv, RVal rv) {
    if (!lv.ty) return;
    /* Array or structure assignment */
    if (lv.ty->ndims > 0 || (lv.ty->kind == TY_STRUCT && !lv.is_string_pv && !lv.is_unspec_pv)) {
        if (rv.kind == VK_AGG) {
            if (lv.ty->ndims == 0 && lv.ty->kind == TY_STRUCT &&
                (lv.ty->is_bit_only || (rv.ty && rv.ty->is_bit_only)) &&
                (lv.bit_off != 0 || lv.bit_off_reg >= 0 || rv.const_off != 0 || rv.reg2 >= 0)) {
                int64_t nbits = lv.ty->size_bits > 0 ? lv.ty->size_bits : (rv.ty ? rv.ty->size_bits : 0);
                if (nbits > 0) {
                    int32_t doff = lv.bit_off_reg >= 0 ? lv.bit_off_reg : emit_const_i64(em, lv.bit_off);
                    int32_t soff = rv.reg2 >= 0 ? rv.reg2 : emit_const_i64(em, rv.const_off);
                    int32_t blen = emit_const_i64(em, nbits);
                    sb_printf(&em->body_buf, "    call @__pl1_bit_copy (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                              lv.ptr_reg, doff, blen, rv.reg, soff, blen);
                    return;
                }
            }
            int64_t sz = lv.ty->size_bytes > 0 ? lv.ty->size_bytes : (rv.ty && rv.ty->size_bytes > 0 ? rv.ty->size_bytes : 8);
            int32_t szr = emit_const_i64(em, sz);
            sb_printf(&em->body_buf, "    memcpy %%v%d, %%v%d, %%v%d, align 1\n",
                      lv.ptr_reg, rv.reg, szr);
            return;
        }
        if (lv.ty->ndims > 0) {
            /* Scalar-to-array broadcast (e.g. arr = 0; or arr = null; or subs->list.element(*) = ...;) */
            int32_t lim = -1;
            int64_t total = 1;
            bool is_dyn_lim = false;
            for (int32_t d = 0; d < lv.ty->ndims; d++) {
                int64_t c = lv.ty->dims[d].c_hi - lv.ty->dims[d].c_lo + 1;
                if (c <= 0 && (lv.ty->has_refer || lv.ty->dims[d].hi != NULL)) {
                    is_dyn_lim = true;
                }
                if (c < 0) c = 0;
                total *= c;
            }
            if (is_dyn_lim) {
                int32_t acc = emit_const_i64(em, 1);
                for (int32_t d = 0; d < lv.ty->ndims; d++) {
                    int32_t dc = -1;
                    if (lv.ty->has_refer && lv.ty->refer_expr && lv.sym && lv.sym->parent) {
                        const char *rname = NULL;
                        if (lv.ty->refer_expr->kind == EX_IDENT) rname = lv.ty->refer_expr->sval;
                        else if (lv.ty->refer_expr->kind == EX_QUAL) rname = lv.ty->refer_expr->field;
                        if (rname) {
                            int64_t rbo = 0;
                            Sym *rf = pl1_resolve_member(em->cur_scope, lv.sym->parent->ty, rname, &rbo);
                            if (rf) {
                                int32_t delta = emit_const_i64(em, (rbo / 8) - lv.sym->byte_offset);
                                int32_t rp = fresh_reg(em);
                                sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", rp, lv.ptr_reg, delta);
                                int32_t rv32 = fresh_reg(em);
                                sb_printf(&em->body_buf, "    %%v%d = load.i32 %%v%d, align 1\n", rv32, rp);
                                int32_t hi64 = fresh_reg(em);
                                sb_printf(&em->body_buf, "    %%v%d = sext.i64 %%v%d\n", hi64, rv32);
                                int32_t lo64 = emit_const_i64(em, lv.ty->dims[d].c_lo);
                                int32_t diff = fresh_reg(em);
                                sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, %%v%d\n", diff, hi64, lo64);
                                dc = fresh_reg(em);
                                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 1\n", dc, diff);
                            }
                        }
                    } else if (lv.ty->dims[d].hi != NULL) {
                        int32_t hi64 = coerce_to_i64(em, emit_expr(em, lv.ty->dims[d].hi));
                        int32_t lo64 = lv.ty->dims[d].lo ? coerce_to_i64(em, emit_expr(em, lv.ty->dims[d].lo))
                                                         : emit_const_i64(em, lv.ty->dims[d].c_lo);
                        int32_t diff = fresh_reg(em);
                        sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, %%v%d\n", diff, hi64, lo64);
                        dc = fresh_reg(em);
                        sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 1\n", dc, diff);
                    }
                    if (dc < 0) dc = emit_const_i64(em, 0);
                    int32_t prod = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, %%v%d\n", prod, acc, dc);
                    acc = prod;
                }
                lim = acc;
            } else {
                lim = emit_const_i64(em, total);
            }
            int64_t stride = lv.ty->dims[lv.ty->ndims - 1].stride_bits;
            Type *ety = pl1_new_type(em->a, lv.ty->kind);
            *ety = *lv.ty;
            ety->ndims = 0;
            ety->dims = NULL;
            ety->layout_done = false;
            pl1_compute_layout(em->cc, ety);
            int32_t iv = hoist_alloca_scalar(em, "i64", 8);
            int32_t z0 = emit_const_i64(em, 0);
            sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", z0, iv);
            int32_t lhdr = fresh_lbl(em), lbody = fresh_lbl(em), ldone = fresh_lbl(em);
            emit_label(em, lhdr);
            int32_t ci = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 8\n", ci, iv);
            int32_t cmp = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = cmp_lt_s.i64 %%v%d, %%v%d\n", cmp, ci, lim);
            sb_printf(&em->body_buf, "    br %%v%d, L%d, L%d\n", cmp, lbody, ldone);
            em->block_terminated = true;
            emit_label(em, lbody);
            LVal elv = lv;
            elv.ty = ety;
            if ((stride & 7) == 0 && lv.bit_off_reg < 0 && (lv.bit_off & 7) == 0) {
                int32_t sbr = emit_const_i64(em, stride / 8);
                int32_t off = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, %%v%d\n", off, ci, sbr);
                int32_t ep = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", ep, lv.ptr_reg, off);
                elv.ptr_reg = ep;
            } else {
                int32_t sbr = emit_const_i64(em, stride);
                int32_t off = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, %%v%d\n", off, ci, sbr);
                int32_t bo = lv.bit_off_reg >= 0 ? lv.bit_off_reg : emit_const_i64(em, lv.bit_off);
                int32_t nbo = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", nbo, bo, off);
                elv.bit_off_reg = nbo;
                elv.bit_off = 0;
            }
            emit_store_lval(em, elv, rv);
            int32_t nx = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 1\n", nx, ci);
            sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", nx, iv);
            sb_printf(&em->body_buf, "    jmp L%d\n", lhdr);
            em->block_terminated = true;
            emit_label(em, ldone);
            return;
        }
        return;
    }

    switch (lv.ty->kind) {
        case TY_FIXED_BIN:
            if (lv.ty->scale != 0) {
                int32_t f = coerce_to_f64(em, rv);
                sb_printf(&em->body_buf, "    store.f64 %%v%d, %%v%d, align 1\n", f, lv.ptr_reg);
            } else if (lv.ty->prec > 31) {
                int32_t v = coerce_to_i64(em, rv);
                sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 1\n", v, lv.ptr_reg);
            } else {
                int32_t v = coerce_to_i32(em, rv);
                sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 1\n", v, lv.ptr_reg);
            }
            return;
        case TY_FIXED_DEC:
        case TY_FLOAT_DEC: {
            int32_t f = coerce_to_f64(em, rv);
            sb_printf(&em->body_buf, "    store.f64 %%v%d, %%v%d, align 1\n", f, lv.ptr_reg);
            return;
        }
        case TY_FLOAT_BIN:
            if (lv.ty->prec > 27) {
                int32_t f = coerce_to_f64(em, rv);
                sb_printf(&em->body_buf, "    store.f64 %%v%d, %%v%d, align 1\n", f, lv.ptr_reg);
            } else {
                int32_t f = coerce_to_f64(em, rv);
                int32_t f32 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = fptrunc.f32 %%v%d\n", f32, f);
                sb_printf(&em->body_buf, "    store.f32 %%v%d, %%v%d, align 1\n", f32, lv.ptr_reg);
            }
            return;
        case TY_OFFSET:
        case TY_CONDITION: {
            int32_t v = coerce_to_i32(em, rv);
            sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 1\n", v, lv.ptr_reg);
            return;
        }
        case TY_PTR:
        case TY_AREA:
        case TY_FILE:
        case TY_FORMAT: {
            int32_t p = rv.kind == VK_PTR ? rv.reg : emit_const_null(em);
            sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align 1\n", p, lv.ptr_reg);
            return;
        }
        case TY_LABEL: {
            int32_t fr = rv.kind == VK_LABEL ? rv.reg : emit_const_null(em);
            int32_t lid = rv.kind == VK_LABEL ? rv.reg2 : emit_const_i32(em, 0);
            sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align 1\n", fr, lv.ptr_reg);
            int32_t cpb = emit_const_i64(em, em->cc->ptr_bytes);
            int32_t p2 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", p2, lv.ptr_reg, cpb);
            sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 1\n", lid, p2);
            return;
        }
        case TY_ENTRY: {
            int32_t fn = rv.kind == VK_ENTRY ? rv.reg : emit_const_null(em);
            int32_t env = rv.kind == VK_ENTRY ? rv.reg2 : emit_const_null(em);
            sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align 1\n", fn, lv.ptr_reg);
            int32_t cpb = emit_const_i64(em, em->cc->ptr_bytes);
            int32_t p2 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", p2, lv.ptr_reg, cpb);
            sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align 1\n", env, p2);
            return;
        }
        case TY_BIT: {
            int64_t dlen_c = lv.const_len > 0 ? lv.const_len : lv.ty->c_len;
            RVal bv = coerce_to_bit(em, rv, dlen_c);
            int32_t soff = bv.reg2 >= 0 ? bv.reg2 : emit_const_i64(em, bv.const_off);
            int32_t slen = bv.len_reg >= 0 ? bv.len_reg : emit_const_i64(em, bv.const_len);
            if (lv.is_varying) {
                /* Clamp slen to max len */
                int32_t maxr = emit_const_i64(em, dlen_c > 0 ? dlen_c : 1024);
                int32_t cl = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = min_s.i64 %%v%d, %%v%d\n", cl, slen, maxr);
                int32_t cl32 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = trunc.i32 %%v%d\n", cl32, cl);
                sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 4\n", cl32, lv.ptr_reg);
                int32_t c4 = emit_const_i64(em, 4);
                int32_t dp = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", dp, lv.ptr_reg, c4);
                int32_t z0 = emit_const_i64(em, 0);
                sb_printf(&em->body_buf, "    call @__pl1_bit_copy (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                          dp, z0, cl, bv.reg, soff, cl);
            } else {
                int32_t doff = lv.bit_off_reg >= 0 ? lv.bit_off_reg : emit_const_i64(em, lv.bit_off);
                int32_t dlen = lv.len_reg >= 0 ? lv.len_reg : emit_const_i64(em, dlen_c);
                sb_printf(&em->body_buf, "    call @__pl1_bit_copy (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                          lv.ptr_reg, doff, dlen, bv.reg, soff, slen);
            }
            return;
        }
        case TY_CHAR:
        case TY_PICTURE: {
            RVal cv = coerce_to_char(em, rv);
            int32_t slen = cv.len_reg >= 0 ? cv.len_reg : emit_const_i64(em, cv.const_len);
            int64_t dlen_c = lv.const_len > 0 ? lv.const_len : lv.ty->c_len;
            if (lv.is_varying) {
                int32_t maxr = emit_const_i64(em, dlen_c > 0 ? dlen_c : 4096);
                int32_t cl = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = min_s.i64 %%v%d, %%v%d\n", cl, slen, maxr);
                int32_t cl32 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = trunc.i32 %%v%d\n", cl32, cl);
                sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 4\n", cl32, lv.ptr_reg);
                int32_t c4 = emit_const_i64(em, 4);
                int32_t dp = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", dp, lv.ptr_reg, c4);
                sb_printf(&em->body_buf, "    call @__pl1_char_copy_pad (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                          dp, cl, cv.reg, cl);
            } else {
                int32_t dlen = lv.len_reg >= 0 ? lv.len_reg : emit_const_i64(em, dlen_c);
                sb_printf(&em->body_buf, "    call @__pl1_char_copy_pad (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                          lv.ptr_reg, dlen, cv.reg, slen);
            }
            return;
        }
        case TY_UNKNOWN:
        case TY_VOID:
        case TY_STRUCT:
            return;
    }
}

/* ========================================================================= */
/* PL/I Builtins & Procedure Call Emission                                   */
/* ========================================================================= */

static bool is_builtin_name(const char *fn) {
    static const char *const kBuiltins[] = {
        "abs", "addr", "addrel", "after", "before", "bin", "binary", "bit",
        "bool", "byte", "ceil", "char", "clock", "collate", "convert", "copy",
        "cos", "cosd", "currentsize", "dim", "divide", "exp", "fixed", "float",
        "floor", "hbound", "index", "lbound", "length", "log", "log10", "log2",
        "ltrim", "max", "min", "mod", "null", "ptr", "rank", "repeat", "reverse",
        "round", "rtrim", "search", "sign", "sin", "sind", "size", "sqrt",
        "string", "substr", "tan", "tand", "translate", "trunc", "unspec", "verify",
        "asin", "acos", "atan", "atan2", "maxlength", "empty"
    };
    for (size_t i = 0; i < sizeof(kBuiltins) / sizeof(kBuiltins[0]); i++) {
        if (str_ieq(fn, kBuiltins[i])) return true;
    }
    return false;
}

/* Materialize an RVal into a temporary stack slot and return (ptr, desc_i64) */
static void materialize_arg(Emitter *em, Expr *arg_e, Type *expected_ty,
                            int32_t *out_ptr, int32_t *out_desc) {
    /* If direct addressable lvalue (not parenthesized!) and type matches, pass directly by address */
    bool is_paren = (arg_e->kind == EX_PAREN);
    if (!is_paren && expr_is_addressable(em, arg_e)) {
        LVal lv = emit_lval(em, arg_e);
        bool compat = true;
        if (expected_ty && expected_ty->kind != TY_UNKNOWN && lv.ty) {
            if (expected_ty->kind == TY_FIXED_BIN && lv.ty->kind == TY_FIXED_BIN) {
                if ((expected_ty->prec > 31) != (lv.ty->prec > 31)) compat = false;
            } else if (expected_ty->kind == TY_CHAR && lv.ty->kind == TY_CHAR) {
                if (expected_ty->is_varying != lv.ty->is_varying) compat = false;
            } else if (expected_ty->kind == TY_BIT && lv.ty->kind == TY_BIT) {
                if (expected_ty->is_varying != lv.ty->is_varying || lv.bit_off != 0 || lv.bit_off_reg >= 0) compat = false;
            } else if (expected_ty->kind != lv.ty->kind) {
                compat = false;
            }
        }
        if (lv.bit_off != 0 || lv.bit_off_reg >= 0) compat = false;
        if (compat) {
            *out_ptr = lv.ptr_reg;
            if (lv.ty && (lv.ty->kind == TY_CHAR || lv.ty->kind == TY_BIT || lv.ty->kind == TY_PICTURE)) {
                if (lv.is_varying) {
                    *out_desc = emit_const_i64(em, lv.const_len > 0 ? lv.const_len : lv.ty->c_len);
                } else if (lv.len_reg >= 0) {
                    *out_desc = lv.len_reg;
                } else {
                    *out_desc = emit_const_i64(em, lv.const_len > 0 ? lv.const_len : lv.ty->c_len);
                }
            } else if (lv.ty && lv.ty->ndims > 0) {
                *out_desc = emit_const_i64(em, lv.ty->dims[0].c_hi - lv.ty->dims[0].c_lo + 1);
            } else {
                *out_desc = emit_const_i64(em, 0);
            }
            return;
        }
    }

    /* Materialize expression / dummy argument into stack temp */
    RVal rv = emit_expr(em, arg_e);
    if (expected_ty && expected_ty->kind == TY_STRUCT && expected_ty->nfields == 0 && rv.kind == VK_AGG && rv.ty) {
        expected_ty = rv.ty;
    }
    if (expected_ty && expected_ty->kind != TY_UNKNOWN && !expected_ty->is_star_len) {
        pl1_compute_layout(em->cc, expected_ty);
        int64_t sz = expected_ty->size_bytes > 0 ? expected_ty->size_bytes : 8;
        int32_t slot = hoist_alloca_bytes(em, sz, 8);
        LVal tlv;
        memset(&tlv, 0, sizeof(tlv));
        tlv.ptr_reg = slot;
        tlv.bit_off_reg = -1;
        tlv.len_reg = -1;
        tlv.ty = expected_ty;
        tlv.is_varying = expected_ty->is_varying;
        tlv.const_len = expected_ty->c_len;
        emit_store_lval(em, tlv, rv);
        *out_ptr = slot;
        *out_desc = emit_const_i64(em, expected_ty->c_len);
        return;
    }

    /* Infer temp type from RVal */
    switch (rv.kind) {
        case VK_I32: {
            int32_t s = hoist_alloca_scalar(em, "i32", 4);
            sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 4\n", rv.reg, s);
            *out_ptr = s;
            *out_desc = emit_const_i64(em, 0);
            break;
        }
        case VK_I64: {
            int32_t s = hoist_alloca_scalar(em, "i64", 8);
            sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", rv.reg, s);
            *out_ptr = s;
            *out_desc = emit_const_i64(em, 0);
            break;
        }
        case VK_F32: {
            int32_t s = hoist_alloca_scalar(em, "f32", 4);
            sb_printf(&em->body_buf, "    store.f32 %%v%d, %%v%d, align 4\n", rv.reg, s);
            *out_ptr = s;
            *out_desc = emit_const_i64(em, 0);
            break;
        }
        case VK_F64: {
            int32_t s = hoist_alloca_scalar(em, "f64", 8);
            sb_printf(&em->body_buf, "    store.f64 %%v%d, %%v%d, align 8\n", rv.reg, s);
            *out_ptr = s;
            *out_desc = emit_const_i64(em, 0);
            break;
        }
        case VK_PTR: {
            int32_t s = hoist_alloca_scalar(em, "ptr", em->cc->ptr_bytes);
            sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", rv.reg, s, em->cc->ptr_bytes);
            *out_ptr = s;
            *out_desc = emit_const_i64(em, 0);
            break;
        }
        case VK_CHAR: {
            if (expected_ty && expected_ty->is_varying) {
                int64_t cap = rv.const_len > 256 ? rv.const_len : 256;
                int32_t s = hoist_alloca_bytes(em, 4 + cap, 4);
                int32_t lr = rv.len_reg >= 0 ? rv.len_reg : emit_const_i64(em, rv.const_len);
                int32_t l32 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = trunc.i32 %%v%d\n", l32, lr);
                sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 4\n", l32, s);
                int32_t c4 = emit_const_i64(em, 4);
                int32_t dp = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", dp, s, c4);
                sb_printf(&em->body_buf, "    call @__pl1_char_copy_pad (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                          dp, lr, rv.reg, lr);
                *out_ptr = s;
                *out_desc = emit_const_i64(em, cap);
            } else {
                *out_ptr = rv.reg;
                *out_desc = rv.len_reg >= 0 ? rv.len_reg : emit_const_i64(em, rv.const_len);
            }
            break;
        }
        case VK_BIT: {
            int32_t soff = rv.reg2 >= 0 ? rv.reg2 : emit_const_i64(em, rv.const_off);
            int32_t slen = rv.len_reg >= 0 ? rv.len_reg : emit_const_i64(em, rv.const_len);
            int32_t dlen = slen;
            int32_t s;
            if (rv.len_reg < 0) {
                int64_t nbytes = (rv.const_len + 7) / 8;
                if (nbytes < 8) nbytes = 8;
                s = hoist_alloca_bytes(em, nbytes, 4);
                dlen = emit_const_i64(em, nbytes * 8);
            } else {
                int32_t c7 = emit_const_i64(em, 7);
                int32_t t1 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", t1, slen, c7);
                int32_t c3 = emit_const_i64(em, 3);
                int32_t t2 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = shr.i64 %%v%d, %%v%d\n", t2, t1, c3);
                int32_t c8 = emit_const_i64(em, 8);
                int32_t nb = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", nb, t2, c8);
                s = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = call @__pl1_alloc (%%v%d)\n", s, nb);
            }
            int32_t z0 = emit_const_i64(em, 0);
            sb_printf(&em->body_buf, "    call @__pl1_bit_copy (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                      s, z0, dlen, rv.reg, soff, slen);
            *out_ptr = s;
            *out_desc = slen;
            break;
        }
        case VK_LABEL:
        case VK_ENTRY: {
            int32_t s = hoist_alloca_bytes(em, em->cc->ptr_bytes * 2, em->cc->ptr_bytes);
            sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", rv.reg, s, em->cc->ptr_bytes);
            int32_t cpb = emit_const_i64(em, em->cc->ptr_bytes);
            int32_t p2 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", p2, s, cpb);
            if (rv.kind == VK_LABEL) {
                sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 4\n", rv.reg2, p2);
            } else {
                sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", rv.reg2, p2, em->cc->ptr_bytes);
            }
            *out_ptr = s;
            *out_desc = emit_const_i64(em, 0);
            break;
        }
        case VK_AGG:
            if (rv.ty && rv.ty->is_bit_only && (rv.const_off != 0 || rv.reg2 >= 0)) {
                int64_t nbytes = rv.ty->size_bytes > 0 ? rv.ty->size_bytes : 8;
                int32_t s = hoist_alloca_bytes(em, nbytes, 4);
                int32_t soff = rv.reg2 >= 0 ? rv.reg2 : emit_const_i64(em, rv.const_off);
                int32_t z0 = emit_const_i64(em, 0);
                int32_t blen = emit_const_i64(em, rv.ty->size_bits);
                sb_printf(&em->body_buf, "    call @__pl1_bit_copy (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                          s, z0, blen, rv.reg, soff, blen);
                *out_ptr = s;
                *out_desc = emit_const_i64(em, nbytes);
            } else {
                *out_ptr = rv.reg;
                *out_desc = emit_const_i64(em, rv.ty ? rv.ty->size_bytes : 0);
            }
            break;
        case VK_NONE: {
            int32_t s = hoist_alloca_scalar(em, "i32", 4);
            *out_ptr = s;
            *out_desc = emit_const_i64(em, 0);
            break;
        }
    }
}

/* Direct C runtime call for `__pl1_*` declared in PL/I driver/support code! */
static RVal emit_c_runtime_call(Emitter *em, const char *fn, Expr **args, int32_t nargs, Sym *sym) {
    int32_t arg_regs[16];
    int32_t na = nargs < 16 ? nargs : 16;
    for (int32_t i = 0; i < na; i++) {
        RVal av = emit_expr(em, args[i]);
        Type *pt = (sym && i < sym->nparam_tys) ? sym->param_tys[i] : NULL;
        if (pt && pt->kind == TY_PTR) {
            if (av.kind == VK_PTR) arg_regs[i] = av.reg;
            else if (av.kind == VK_CHAR || av.kind == VK_BIT || av.kind == VK_AGG) arg_regs[i] = av.reg;
            else arg_regs[i] = emit_const_null(em);
        } else if (pt && pt->kind == TY_FIXED_BIN && pt->prec > 31) {
            arg_regs[i] = coerce_to_i64(em, av);
        } else if (pt && pt->kind == TY_FIXED_BIN) {
            arg_regs[i] = coerce_to_i32(em, av);
        } else if (pt && (pt->kind == TY_FLOAT_BIN || pt->kind == TY_FLOAT_DEC)) {
            arg_regs[i] = coerce_to_f64(em, av);
        } else {
            if (av.kind == VK_PTR || av.kind == VK_CHAR || av.kind == VK_BIT) arg_regs[i] = av.reg;
            else if (av.kind == VK_I64) arg_regs[i] = av.reg;
            else if (av.kind == VK_F64) arg_regs[i] = av.reg;
            else arg_regs[i] = coerce_to_i32(em, av);
        }
    }

    RVal res;
    memset(&res, 0, sizeof(res));
    res.reg2 = -1;
    res.len_reg = -1;
    bool has_ret = sym && sym->has_returns && sym->ret_ty && sym->ret_ty->kind != TY_VOID;
    if (has_ret) {
        int32_t r = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = call @%s (", r, fn);
        for (int32_t i = 0; i < na; i++) {
            if (i > 0) sb_printf(&em->body_buf, ", ");
            sb_printf(&em->body_buf, "%%v%d", arg_regs[i]);
        }
        sb_printf(&em->body_buf, ")\n");
        res.reg = r;
        res.ty = sym->ret_ty;
        if (sym->ret_ty->kind == TY_PTR) res.kind = VK_PTR;
        else if (sym->ret_ty->kind == TY_FIXED_BIN && sym->ret_ty->prec > 31) res.kind = VK_I64;
        else if (sym->ret_ty->kind == TY_FIXED_BIN) res.kind = VK_I32;
        else if (sym->ret_ty->kind == TY_FLOAT_BIN) res.kind = VK_F64;
        else res.kind = VK_I32;
    } else {
        sb_printf(&em->body_buf, "    call @%s (", fn);
        for (int32_t i = 0; i < na; i++) {
            if (i > 0) sb_printf(&em->body_buf, ", ");
            sb_printf(&em->body_buf, "%%v%d", arg_regs[i]);
        }
        sb_printf(&em->body_buf, ")\n");
    }
    return res;
}

static RVal emit_builtin_call(Emitter *em, const char *fn, Expr **args, int32_t nargs) {
    RVal r;
    memset(&r, 0, sizeof(r));
    r.reg2 = -1;
    r.len_reg = -1;

    if (str_ieq(fn, "null")) {
        r.kind = VK_PTR;
        r.reg = emit_const_null(em);
        return r;
    }
    if (str_ieq(fn, "empty")) {
        r.kind = VK_PTR;
        r.reg = emit_const_null(em);
        return r;
    }
    if (str_ieq(fn, "addr") && nargs >= 1) {
        LVal lv = emit_lval(em, args[0]);
        r.kind = VK_PTR;
        r.reg = lv.ptr_reg;
        return r;
    }
    if (str_ieq(fn, "addrel") && nargs >= 2) {
        RVal pv = emit_expr(em, args[0]);
        RVal ov = emit_expr(em, args[1]);
        int32_t o64 = coerce_to_i64(em, ov);
        /* 1 word = 4 bytes (matches words_per_varying_string_header = 1 -> 4 bytes!) */
        int32_t bytes = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, 4\n", bytes, o64);
        int32_t np = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", np, pv.reg, bytes);
        r.kind = VK_PTR;
        r.reg = np;
        return r;
    }
    if (str_ieq(fn, "ptr") && nargs >= 2) {
        /* ptr(base_ptr, offset) -> base_ptr + offset*4 */
        RVal pv = emit_expr(em, args[0]);
        RVal ov = emit_expr(em, args[1]);
        int32_t o64 = coerce_to_i64(em, ov);
        int32_t bytes = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, 4\n", bytes, o64);
        int32_t np = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", np, pv.reg, bytes);
        r.kind = VK_PTR;
        r.reg = np;
        return r;
    }
    if (str_ieq(fn, "length") && nargs >= 1) {
        RVal v = emit_expr(em, args[0]);
        r.kind = VK_I32;
        if (v.kind == VK_CHAR || v.kind == VK_BIT) {
            if (v.len_reg >= 0) {
                int32_t l32 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = trunc.i32 %%v%d\n", l32, v.len_reg);
                r.reg = l32;
            } else {
                r.reg = emit_const_i32(em, (int32_t)v.const_len);
            }
        } else {
            r.reg = emit_const_i32(em, 0);
        }
        return r;
    }
    if (str_ieq(fn, "maxlength") && nargs >= 1) {
        LVal lv = emit_lval(em, args[0]);
        r.kind = VK_I32;
        r.reg = emit_const_i32(em, lv.ty ? (int32_t)lv.ty->c_len : 0);
        return r;
    }
    if ((str_ieq(fn, "size") || str_ieq(fn, "currentsize")) && nargs >= 1) {
        LVal lv = emit_lval(em, args[0]);
        int64_t words = lv.ty ? (lv.ty->size_bytes + 3) / 4 : 1;
        r.kind = VK_I32;
        r.reg = emit_const_i32(em, (int32_t)words);
        return r;
    }
    if ((str_ieq(fn, "hbound") || str_ieq(fn, "lbound") || str_ieq(fn, "dim")) && nargs >= 1) {
        int64_t d = 1;
        if (nargs >= 2) pl1_eval_const_int(em->cur_scope, args[1], &d);
        LVal lv = emit_lval(em, args[0]);
        int64_t res = 1;
        if (lv.ty && d >= 1 && d <= lv.ty->ndims) {
            DimSpec *ds = &lv.ty->dims[d - 1];
            if (str_ieq(fn, "lbound")) res = ds->c_lo;
            else if (str_ieq(fn, "hbound")) res = ds->c_hi;
            else res = ds->c_hi - ds->c_lo + 1;
        }
        r.kind = VK_I32;
        r.reg = emit_const_i32(em, (int32_t)res);
        return r;
    }
    if (str_ieq(fn, "substr") && nargs >= 2) {
        RVal v = emit_expr(em, args[0]);
        RVal pos_v = emit_expr(em, args[1]);
        int32_t pos64 = coerce_to_i64(em, pos_v);
        int32_t pm1 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, 1\n", pm1, pos64);
        int32_t len_reg;
        if (nargs >= 3) {
            RVal lv = emit_expr(em, args[2]);
            len_reg = coerce_to_i64(em, lv);
        } else {
            int32_t bl = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
            len_reg = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, %%v%d\n", len_reg, bl, pm1);
        }
        if (v.kind == VK_BIT) {
            int32_t bo = v.reg2 >= 0 ? v.reg2 : emit_const_i64(em, v.const_off);
            int32_t nbo = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", nbo, bo, pm1);
            r.kind = VK_BIT;
            r.reg = v.reg;
            r.reg2 = nbo;
            r.len_reg = len_reg;
            if (nargs >= 3) {
                int64_t cv = 0;
                if (pl1_eval_const_int(em->cur_scope, args[2], &cv)) r.const_len = cv;
            }
        } else {
            RVal cv = coerce_to_char(em, v);
            int32_t np = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", np, cv.reg, pm1);
            r.kind = VK_CHAR;
            r.reg = np;
            r.len_reg = len_reg;
            if (nargs >= 3) {
                int64_t cl = 0;
                if (pl1_eval_const_int(em->cur_scope, args[2], &cl)) r.const_len = cl;
            }
        }
        return r;
    }
    if (str_ieq(fn, "string") && nargs == 1) {
        LVal lv = emit_lval(em, args[0]);
        if (lv.ty && lv.ty->is_char_only) {
            r.kind = VK_CHAR;
            r.reg = lv.ptr_reg;
            r.const_len = lv.ty->size_bits / 8;
        } else {
            r.kind = VK_BIT;
            r.reg = lv.ptr_reg;
            r.reg2 = lv.bit_off_reg;
            r.const_off = lv.bit_off;
            r.const_len = lv.ty ? lv.ty->size_bits : 32;
        }
        return r;
    }
    if (str_ieq(fn, "unspec") && nargs == 1) {
        if (expr_is_addressable(em, args[0])) {
            LVal lv = emit_lval(em, args[0]);
            r.kind = VK_BIT;
            r.reg = lv.ptr_reg;
            r.reg2 = lv.bit_off_reg;
            r.const_off = lv.bit_off;
            r.const_len = lv.ty ? (lv.ty->size_bytes > 0 ? lv.ty->size_bytes * 8 : lv.ty->size_bits) : 32;
            return r;
        }
        /* Non-addressable expression (e.g. unspec(substr(word, 1, 1))) */
        RVal v = emit_expr(em, args[0]);
        if (v.kind == VK_CHAR) {
            r.kind = VK_BIT;
            r.reg = v.reg;
            r.reg2 = -1;
            r.const_off = 0;
            if (v.len_reg >= 0) {
                int32_t b8 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, 8\n", b8, v.len_reg);
                r.len_reg = b8;
            } else {
                r.const_len = v.const_len * 8;
            }
            return r;
        }
        int32_t ptr_r, desc_r;
        materialize_arg(em, args[0], NULL, &ptr_r, &desc_r);
        r.kind = VK_BIT;
        r.reg = ptr_r;
        r.reg2 = -1;
        r.const_off = 0;
        r.const_len = (v.kind == VK_I64 || v.kind == VK_F64 || v.kind == VK_PTR) ? 64 : 32;
        return r;
    }
    if (str_ieq(fn, "rank") && nargs >= 1) {
        RVal cv = coerce_to_char(em, emit_expr(em, args[0]));
        int32_t b = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.i8 %%v%d, align 1\n", b, cv.reg);
        int32_t z = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = zext.i32 %%v%d\n", z, b);
        r.kind = VK_I32;
        r.reg = z;
        return r;
    }
    if (str_ieq(fn, "byte") && nargs >= 1) {
        int32_t iv = coerce_to_i32(em, emit_expr(em, args[0]));
        int32_t b = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = trunc.i8 %%v%d\n", b, iv);
        int32_t buf = hoist_alloca_bytes(em, 4, 4);
        sb_printf(&em->body_buf, "    store.i8 %%v%d, %%v%d, align 1\n", b, buf);
        r.kind = VK_CHAR;
        r.reg = buf;
        r.const_len = 1;
        return r;
    }
    if (str_ieq(fn, "collate")) {
        uint8_t tbl[128];
        for (int i = 0; i < 128; i++) tbl[i] = (uint8_t)i;
        const char *sym = emit_rodata_bytes(em, tbl, 128, 4);
        int32_t p = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = addr @%s\n", p, sym);
        r.kind = VK_CHAR;
        r.reg = p;
        r.const_len = 128;
        return r;
    }
    if (str_ieq(fn, "binary") || str_ieq(fn, "bin") || str_ieq(fn, "fixed")) {
        if (nargs < 1) { r.kind = VK_I32; r.reg = emit_const_i32(em, 0); return r; }
        RVal v = emit_expr(em, args[0]);
        int64_t prec = 17;
        if (nargs >= 2) pl1_eval_const_int(em->cur_scope, args[1], &prec);
        /* Special case: binary(unspec(char1), 9) -> ASCII byte value 0..255! */
        if (v.kind == VK_BIT && args[0]->kind == EX_CALL && args[0]->lhs &&
            args[0]->lhs->kind == EX_IDENT && str_ieq(args[0]->lhs->sval, "unspec")) {
            int32_t b = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.i8 %%v%d, align 1\n", b, v.reg);
            int32_t z = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = zext.i32 %%v%d\n", z, b);
            r.kind = VK_I32;
            r.reg = z;
            return r;
        }
        if (prec > 31) {
            r.kind = VK_I64;
            r.reg = coerce_to_i64(em, v);
        } else {
            r.kind = VK_I32;
            r.reg = coerce_to_i32(em, v);
        }
        return r;
    }
    if (str_ieq(fn, "float") && nargs >= 1) {
        r.kind = VK_F64;
        r.reg = coerce_to_f64(em, emit_expr(em, args[0]));
        return r;
    }
    if (str_ieq(fn, "bit") && nargs >= 1) {
        int64_t len = 0;
        if (nargs >= 2) pl1_eval_const_int(em->cur_scope, args[1], &len);
        RVal v = emit_expr(em, args[0]);
        if (len <= 0) {
            if (v.kind == VK_BIT && v.len_reg < 0) len = v.const_len;
            else if (v.kind == VK_CHAR) len = (v.len_reg < 0 && v.const_len > 0) ? v.const_len : 2048;
            else if (args[0]->kind == EX_CALL && args[0]->lhs && args[0]->lhs->kind == EX_IDENT &&
                     (str_ieq(args[0]->lhs->sval, "binary") || str_ieq(args[0]->lhs->sval, "bin") ||
                      str_ieq(args[0]->lhs->sval, "fixed")) && args[0]->nargs >= 2) {
                int64_t bp = 0;
                if (pl1_eval_const_int(em->cur_scope, args[0]->args[1], &bp) && bp > 0) len = bp;
            }
            if (len <= 0) len = 18;
        }
        RVal bv = coerce_to_bit(em, v, len);
        if (nargs >= 2) {
            int32_t dlen = coerce_to_i64(em, emit_expr(em, args[1]));
            int64_t alloc_b = len > 0 ? (len + 7) / 8 + 4 : 64;
            int32_t buf = hoist_alloca_bytes(em, alloc_b, 4);
            int32_t soff = bv.reg2 >= 0 ? bv.reg2 : emit_const_i64(em, bv.const_off);
            int32_t slen = bv.len_reg >= 0 ? bv.len_reg : emit_const_i64(em, bv.const_len);
            int32_t z0 = emit_const_i64(em, 0);
            sb_printf(&em->body_buf, "    call @__pl1_bit_copy (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                      buf, z0, dlen, bv.reg, soff, slen);
            r.kind = VK_BIT;
            r.reg = buf;
            r.len_reg = dlen;
            r.const_len = len;
            return r;
        }
        return bv;
    }
    if (str_ieq(fn, "char") && nargs >= 1) {
        RVal cv = coerce_to_char(em, emit_expr(em, args[0]));
        if (nargs >= 2) {
            int64_t c_len = 0;
            pl1_eval_const_int(em->cur_scope, args[1], &c_len);
            int32_t dl = coerce_to_i64(em, emit_expr(em, args[1]));
            int32_t buf = hoist_alloca_bytes(em, c_len > 0 ? c_len + 4 : 256, 4);
            int32_t sl = cv.len_reg >= 0 ? cv.len_reg : emit_const_i64(em, cv.const_len);
            sb_printf(&em->body_buf, "    call @__pl1_char_copy_pad (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                      buf, dl, cv.reg, sl);
            r.kind = VK_CHAR;
            r.reg = buf;
            r.len_reg = dl;
            r.const_len = c_len;
            return r;
        }
        return cv;
    }
    if (str_ieq(fn, "divide") && nargs >= 2) {
        RVal a = emit_expr(em, args[0]);
        RVal b = emit_expr(em, args[1]);
        int64_t prec = 17, scale = 0;
        if (nargs >= 3) pl1_eval_const_int(em->cur_scope, args[2], &prec);
        if (nargs >= 4) pl1_eval_const_int(em->cur_scope, args[3], &scale);
        if (scale != 0 || a.kind == VK_F64 || b.kind == VK_F64) {
            int32_t fa = coerce_to_f64(em, a);
            int32_t fb = coerce_to_f64(em, b);
            int32_t q = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = fdiv.f64 %%v%d, %%v%d\n", q, fa, fb);
            r.kind = VK_F64;
            r.reg = q;
        } else {
            int32_t ia = coerce_to_i64(em, a);
            int32_t ib = coerce_to_i64(em, b);
            int32_t q = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = div_s.i64 %%v%d, %%v%d\n", q, ia, ib);
            if (prec > 31) { r.kind = VK_I64; r.reg = q; }
            else {
                int32_t q32 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = trunc.i32 %%v%d\n", q32, q);
                r.kind = VK_I32;
                r.reg = q32;
            }
        }
        return r;
    }
    if (str_ieq(fn, "mod") && nargs >= 2) {
        RVal a = emit_expr(em, args[0]);
        RVal b = emit_expr(em, args[1]);
        if (a.kind == VK_F64 || b.kind == VK_F64) {
            int32_t fa = coerce_to_f64(em, a);
            int32_t fb = coerce_to_f64(em, b);
            int32_t q = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_mod_f64 (%%v%d, %%v%d)\n", q, fa, fb);
            r.kind = VK_F64; r.reg = q;
        } else {
            int32_t ia = coerce_to_i64(em, a);
            int32_t ib = coerce_to_i64(em, b);
            int32_t q = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_mod_i64 (%%v%d, %%v%d)\n", q, ia, ib);
            r.kind = VK_I64; r.reg = q;
        }
        return r;
    }
    if ((str_ieq(fn, "max") || str_ieq(fn, "min")) && nargs >= 2) {
        bool is_max = str_ieq(fn, "max");
        RVal acc = emit_expr(em, args[0]);
        bool use_fp = (acc.kind == VK_F64 || acc.kind == VK_F32);
        int32_t cur_r = use_fp ? coerce_to_f64(em, acc) : coerce_to_i64(em, acc);
        for (int32_t i = 1; i < nargs; i++) {
            RVal nxt = emit_expr(em, args[i]);
            if (use_fp || nxt.kind == VK_F64 || nxt.kind == VK_F32) {
                if (!use_fp) {
                    int32_t f = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = sitofp.f64 %%v%d\n", f, cur_r);
                    cur_r = f;
                    use_fp = true;
                }
                int32_t nf = coerce_to_f64(em, nxt);
                int32_t res = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = %s.f64 %%v%d, %%v%d\n",
                          res, is_max ? "fmax" : "fmin", cur_r, nf);
                cur_r = res;
            } else {
                int32_t ni = coerce_to_i64(em, nxt);
                int32_t res = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = %s.i64 %%v%d, %%v%d\n",
                          res, is_max ? "max_s" : "min_s", cur_r, ni);
                cur_r = res;
            }
        }
        r.kind = use_fp ? VK_F64 : VK_I64;
        r.reg = cur_r;
        return r;
    }
    if (str_ieq(fn, "abs") && nargs >= 1) {
        RVal v = emit_expr(em, args[0]);
        if (v.kind == VK_F64 || v.kind == VK_F32) {
            int32_t f = coerce_to_f64(em, v);
            int32_t q = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = fabs.f64 %%v%d\n", q, f);
            r.kind = VK_F64; r.reg = q;
        } else {
            int32_t iv = coerce_to_i64(em, v);
            int32_t q = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = abs.i64 %%v%d\n", q, iv);
            r.kind = VK_I64; r.reg = q;
        }
        return r;
    }
    if (str_ieq(fn, "sign") && nargs >= 1) {
        RVal v = emit_expr(em, args[0]);
        int32_t iv = coerce_to_i64(em, v);
        int32_t gt = fresh_reg(em), lt = fresh_reg(em), g32 = fresh_reg(em), l32 = fresh_reg(em), q = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = cmp_gt_s.i64 %%v%d, 0\n", gt, iv);
        sb_printf(&em->body_buf, "    %%v%d = cmp_lt_s.i64 %%v%d, 0\n", lt, iv);
        sb_printf(&em->body_buf, "    %%v%d = zext.i32 %%v%d\n", g32, gt);
        sb_printf(&em->body_buf, "    %%v%d = zext.i32 %%v%d\n", l32, lt);
        sb_printf(&em->body_buf, "    %%v%d = sub.i32 %%v%d, %%v%d\n", q, g32, l32);
        r.kind = VK_I32; r.reg = q;
        return r;
    }
    if (str_ieq(fn, "bool") && nargs >= 3) {
        RVal a = coerce_to_bit(em, emit_expr(em, args[0]), 36);
        RVal b = coerce_to_bit(em, emit_expr(em, args[1]), 36);
        RVal f = coerce_to_bit(em, emit_expr(em, args[2]), 4);
        int32_t aoff = a.reg2 >= 0 ? a.reg2 : emit_const_i64(em, a.const_off);
        int32_t alen = a.len_reg >= 0 ? a.len_reg : emit_const_i64(em, a.const_len);
        int32_t boff = b.reg2 >= 0 ? b.reg2 : emit_const_i64(em, b.const_off);
        int32_t blen = b.len_reg >= 0 ? b.len_reg : emit_const_i64(em, b.const_len);
        int32_t foff = f.reg2 >= 0 ? f.reg2 : emit_const_i64(em, f.const_off);
        int64_t mlen = a.const_len > b.const_len ? a.const_len : b.const_len;
        if (mlen < 64) mlen = 64;
        int32_t buf = hoist_alloca_bytes(em, (mlen + 7) / 8 + 8, 4);
        int32_t z0 = emit_const_i64(em, 0);
        int32_t rl = fresh_reg(em);
        sb_printf(&em->body_buf,
                  "    %%v%d = call @__pl1_bit_bool (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                  rl, buf, z0, a.reg, aoff, alen, b.reg, boff, blen, f.reg, foff);
        r.kind = VK_BIT; r.reg = buf; r.len_reg = rl; r.const_len = mlen;
        return r;
    }
    if ((str_ieq(fn, "index") || str_ieq(fn, "verify") || str_ieq(fn, "search")) && nargs >= 2) {
        RVal a = emit_expr(em, args[0]);
        RVal b = emit_expr(em, args[1]);
        if (str_ieq(fn, "index") && a.kind == VK_BIT) {
            RVal bb = coerce_to_bit(em, b, 1);
            int32_t ao = a.reg2 >= 0 ? a.reg2 : emit_const_i64(em, a.const_off);
            int32_t al = a.len_reg >= 0 ? a.len_reg : emit_const_i64(em, a.const_len);
            int32_t bo = bb.reg2 >= 0 ? bb.reg2 : emit_const_i64(em, bb.const_off);
            int32_t bl = bb.len_reg >= 0 ? bb.len_reg : emit_const_i64(em, bb.const_len);
            int32_t q = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_bit_index (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                      q, a.reg, ao, al, bb.reg, bo, bl);
            r.kind = VK_I32; r.reg = q;
            return r;
        }
        RVal ca = coerce_to_char(em, a);
        RVal cb = coerce_to_char(em, b);
        int32_t al = ca.len_reg >= 0 ? ca.len_reg : emit_const_i64(em, ca.const_len);
        int32_t bl = cb.len_reg >= 0 ? cb.len_reg : emit_const_i64(em, cb.const_len);
        const char *rt = str_ieq(fn, "index") ? "__pl1_char_index" :
                         (str_ieq(fn, "verify") ? "__pl1_char_verify" : "__pl1_char_search");
        int32_t q = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = call @%s (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                  q, rt, ca.reg, al, cb.reg, bl);
        r.kind = VK_I32; r.reg = q;
        return r;
    }
    if ((str_ieq(fn, "ltrim") || str_ieq(fn, "rtrim")) && nargs >= 1) {
        RVal s = coerce_to_char(em, emit_expr(em, args[0]));
        int32_t sl = s.len_reg >= 0 ? s.len_reg : emit_const_i64(em, s.const_len);
        int32_t set_p, set_l;
        if (nargs >= 2) {
            RVal st = coerce_to_char(em, emit_expr(em, args[1]));
            set_p = st.reg;
            set_l = st.len_reg >= 0 ? st.len_reg : emit_const_i64(em, st.const_len);
        } else {
            const uint8_t sp[1] = { ' ' };
            const char *sym = emit_rodata_bytes(em, sp, 1, 1);
            set_p = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = addr @%s\n", set_p, sym);
            set_l = emit_const_i64(em, 1);
        }
        if (str_ieq(fn, "ltrim")) {
            int32_t off32 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_char_ltrim_off (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                      off32, s.reg, sl, set_p, set_l);
            int32_t off64 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sext.i64 %%v%d\n", off64, off32);
            int32_t np = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", np, s.reg, off64);
            int32_t nl = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, %%v%d\n", nl, sl, off64);
            r.kind = VK_CHAR; r.reg = np; r.len_reg = nl;
        } else {
            int32_t nl32 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_char_rtrim_len (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                      nl32, s.reg, sl, set_p, set_l);
            int32_t nl64 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sext.i64 %%v%d\n", nl64, nl32);
            r.kind = VK_CHAR; r.reg = s.reg; r.len_reg = nl64;
        }
        return r;
    }
    if ((str_ieq(fn, "before") || str_ieq(fn, "after")) && nargs >= 2) {
        RVal s = coerce_to_char(em, emit_expr(em, args[0]));
        RVal d = coerce_to_char(em, emit_expr(em, args[1]));
        int32_t sl = s.len_reg >= 0 ? s.len_reg : emit_const_i64(em, s.const_len);
        int32_t dl = d.len_reg >= 0 ? d.len_reg : emit_const_i64(em, d.const_len);
        int32_t idx32 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = call @__pl1_char_index (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                  idx32, s.reg, sl, d.reg, dl);
        int32_t idx64 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = sext.i64 %%v%d\n", idx64, idx32);
        int32_t found = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = cmp_gt_s.i64 %%v%d, 0\n", found, idx64);
        if (str_ieq(fn, "before")) {
            int32_t im1 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, 1\n", im1, idx64);
            int32_t nl = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = select.i64 %%v%d, %%v%d, %%v%d\n", nl, found, im1, sl);
            r.kind = VK_CHAR; r.reg = s.reg; r.len_reg = nl;
        } else {
            int32_t im1 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, 1\n", im1, idx64);
            int32_t start = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", start, im1, dl);
            int32_t rem = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, %%v%d\n", rem, sl, start);
            int32_t z0 = emit_const_i64(em, 0);
            int32_t nl = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = select.i64 %%v%d, %%v%d, %%v%d\n", nl, found, rem, z0);
            int32_t st_eff = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = select.i64 %%v%d, %%v%d, %%v%d\n", st_eff, found, start, z0);
            int32_t np = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", np, s.reg, st_eff);
            r.kind = VK_CHAR; r.reg = np; r.len_reg = nl;
        }
        return r;
    }
    if (str_ieq(fn, "reverse") && nargs >= 1) {
        RVal v = emit_expr(em, args[0]);
        if (v.kind == VK_BIT) {
            int32_t off = v.reg2 >= 0 ? v.reg2 : emit_const_i64(em, v.const_off);
            int32_t len = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
            int32_t buf = hoist_alloca_bytes(em, 64, 4);
            int32_t z0 = emit_const_i64(em, 0);
            sb_printf(&em->body_buf, "    call @__pl1_bit_reverse (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                      buf, z0, v.reg, off, len);
            r.kind = VK_BIT; r.reg = buf; r.len_reg = len; r.const_len = v.const_len;
        } else {
            RVal cv = coerce_to_char(em, v);
            int32_t len = cv.len_reg >= 0 ? cv.len_reg : emit_const_i64(em, cv.const_len);
            int32_t buf = hoist_alloca_bytes(em, 512, 4);
            sb_printf(&em->body_buf, "    call @__pl1_char_reverse (%%v%d, %%v%d, %%v%d)\n", buf, cv.reg, len);
            r.kind = VK_CHAR; r.reg = buf; r.len_reg = len;
        }
        return r;
    }
    if ((str_ieq(fn, "copy") || str_ieq(fn, "repeat")) && nargs >= 2) {
        RVal s = coerce_to_char(em, emit_expr(em, args[0]));
        int32_t cnt = coerce_to_i64(em, emit_expr(em, args[1]));
        if (str_ieq(fn, "repeat")) {
            int32_t p1 = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 1\n", p1, cnt);
            cnt = p1;
        }
        int32_t sl = s.len_reg >= 0 ? s.len_reg : emit_const_i64(em, s.const_len);
        int32_t buf = hoist_alloca_bytes(em, 512, 4);
        int32_t cap = emit_const_i64(em, 512);
        int32_t rl = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = call @__pl1_char_repeat (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                  rl, buf, cap, s.reg, sl, cnt);
        r.kind = VK_CHAR; r.reg = buf; r.len_reg = rl;
        return r;
    }
    if (str_ieq(fn, "translate") && nargs >= 2) {
        RVal s = coerce_to_char(em, emit_expr(em, args[0]));
        RVal rr = coerce_to_char(em, emit_expr(em, args[1]));
        int32_t sl = s.len_reg >= 0 ? s.len_reg : emit_const_i64(em, s.const_len);
        int32_t rl = rr.len_reg >= 0 ? rr.len_reg : emit_const_i64(em, rr.const_len);
        int32_t pp, pl;
        if (nargs >= 3) {
            RVal pv = coerce_to_char(em, emit_expr(em, args[2]));
            pp = pv.reg;
            pl = pv.len_reg >= 0 ? pv.len_reg : emit_const_i64(em, pv.const_len);
        } else {
            pp = emit_const_null(em);
            pl = emit_const_i64(em, 0);
        }
        int32_t buf = hoist_alloca_bytes(em, 512, 4);
        sb_printf(&em->body_buf,
                  "    call @__pl1_char_translate (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                  buf, s.reg, sl, rr.reg, rl, pp, pl);
        r.kind = VK_CHAR; r.reg = buf; r.len_reg = sl;
        return r;
    }
    if (str_ieq(fn, "clock")) {
        int32_t q = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = call @__pl1_clock ()\n", q);
        r.kind = VK_I64; r.reg = q;
        return r;
    }
    if (str_ieq(fn, "convert") && nargs >= 2) {
        /* convert(target_var, src_expr): coerce src_expr to target_var's type */
        LVal tlv = emit_lval(em, args[0]);
        RVal sv = emit_expr(em, args[1]);
        if (tlv.ty && tlv.ty->kind == TY_FIXED_BIN) {
            r.kind = tlv.ty->prec > 31 ? VK_I64 : VK_I32;
            r.reg = tlv.ty->prec > 31 ? coerce_to_i64(em, sv) : coerce_to_i32(em, sv);
            return r;
        }
        return sv;
    }
    /* Math builtins */
    if (nargs >= 1) {
        const char *mfn = NULL;
        if (str_ieq(fn, "ceil")) mfn = "__pl1_ceil";
        else if (str_ieq(fn, "floor")) mfn = "__pl1_floor";
        else if (str_ieq(fn, "round")) mfn = "__pl1_round";
        else if (str_ieq(fn, "trunc")) mfn = "__pl1_trunc";
        else if (str_ieq(fn, "sqrt")) mfn = "__pl1_sqrt";
        else if (str_ieq(fn, "exp")) mfn = "__pl1_exp";
        else if (str_ieq(fn, "log")) mfn = "__pl1_log";
        else if (str_ieq(fn, "log2")) mfn = "__pl1_log2";
        else if (str_ieq(fn, "log10")) mfn = "__pl1_log10";
        else if (str_ieq(fn, "sin")) mfn = "__pl1_sin";
        else if (str_ieq(fn, "cos")) mfn = "__pl1_cos";
        else if (str_ieq(fn, "tan")) mfn = "__pl1_tan";
        else if (str_ieq(fn, "sind")) mfn = "__pl1_sind";
        else if (str_ieq(fn, "cosd")) mfn = "__pl1_cosd";
        else if (str_ieq(fn, "tand")) mfn = "__pl1_tand";
        else if (str_ieq(fn, "asin")) mfn = "__pl1_asin";
        else if (str_ieq(fn, "acos")) mfn = "__pl1_acos";
        else if (str_ieq(fn, "atan")) mfn = nargs >= 2 ? "__pl1_atan2" : "__pl1_atan";
        if (mfn) {
            int32_t f1 = coerce_to_f64(em, emit_expr(em, args[0]));
            int32_t q = fresh_reg(em);
            if (nargs >= 2 && str_ieq(fn, "atan")) {
                int32_t f2 = coerce_to_f64(em, emit_expr(em, args[1]));
                sb_printf(&em->body_buf, "    %%v%d = call @%s (%%v%d, %%v%d)\n", q, mfn, f1, f2);
            } else {
                sb_printf(&em->body_buf, "    %%v%d = call @%s (%%v%d)\n", q, mfn, f1);
            }
            if (str_ieq(fn, "ceil") || str_ieq(fn, "floor") || str_ieq(fn, "trunc")) {
                int32_t i = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = fptosi.i64 %%v%d\n", i, q);
                r.kind = VK_I64; r.reg = i;
            } else {
                r.kind = VK_F64; r.reg = q;
            }
            return r;
        }
    }

    r.kind = VK_I32;
    r.reg = emit_const_i32(em, 0);
    return r;
}

static RVal emit_proc_call(Emitter *em, Expr *callee_e, Expr **args, int32_t nargs, bool is_stmt_call) {
    RVal res;
    memset(&res, 0, sizeof(res));
    res.reg2 = -1;
    res.len_reg = -1;

    Sym *sym = NULL;
    const char *direct_mangled = NULL;
    int32_t direct_env = -1;
    bool is_indirect = false;
    int32_t ind_fn = -1, ind_env = -1;
    Type *ret_ty = NULL;
    bool has_returns = false;

    if (callee_e->kind == EX_IDENT) {
        sym = pl1_scope_lookup(em->cur_scope, callee_e->sval);
        if (sym && sym->is_c_extern) {
            char cname[128];
            const char *fnm = sym->name;
            if (strncmp(fnm, "pl1rt_", 6) == 0) {
                snprintf(cname, sizeof(cname), "__pl1_%s", fnm + 6);
                fnm = cname;
            }
            return emit_c_runtime_call(em, fnm, args, nargs, sym);
        }
        if (sym && sym->sc == SC_ENTRY_INT) {
            direct_mangled = sym->mangled;
            direct_env = emit_frame_for_scope(em, sym->owner_scope->proc_scope);
            has_returns = sym->has_returns;
            ret_ty = sym->ret_ty;
        } else if (sym && sym->sc == SC_ENTRY_EXT && !sym->is_entry_var) {
            direct_mangled = sym->mangled;
            direct_env = emit_const_null(em);
            has_returns = sym->has_returns;
            ret_ty = sym->ret_ty;
        } else if (sym && (sym->is_entry_var || (sym->ty && sym->ty->kind == TY_ENTRY))) {
            LVal elv = emit_sym_lval(em, sym);
            RVal ev = emit_load_lval(em, elv);
            is_indirect = true;
            ind_fn = ev.reg;
            ind_env = ev.reg2;
            has_returns = sym->has_returns;
            ret_ty = sym->ret_ty;
        } else {
            /* Implicit external entry */
            if (strncmp(callee_e->sval, "__pl1_", 6) == 0) {
                return emit_c_runtime_call(em, callee_e->sval, args, nargs, NULL);
            }
            direct_mangled = pl1_mangle_entry(em->a, callee_e->sval);
            direct_env = emit_const_null(em);
            has_returns = !is_stmt_call;
        }
    } else {
        /* Indirect call through expression (e.g. entry array or struct member) */
        RVal ev = emit_expr(em, callee_e);
        is_indirect = true;
        ind_fn = ev.reg;
        ind_env = ev.reg2 >= 0 ? ev.reg2 : emit_const_null(em);
        has_returns = !is_stmt_call;
    }

    if (!is_stmt_call && !has_returns) {
        has_returns = true;
    }

    /* Build arg pointer array & descriptor array on stack */
    int32_t total_slots = nargs + (has_returns ? 1 : 0);
    int32_t alloc_slots = total_slots > 0 ? total_slots : 1;
    int32_t pb = em->cc->ptr_bytes;
    int32_t args_arr = hoist_alloca_bytes(em, (int64_t)alloc_slots * pb, pb);
    int32_t descs_arr = hoist_alloca_bytes(em, (int64_t)alloc_slots * 8, 8);

    for (int32_t i = 0; i < nargs; i++) {
        Type *exp_ty = (sym && i < sym->nparam_tys) ? sym->param_tys[i] : NULL;
        int32_t ap = -1, dp = -1;
        materialize_arg(em, args[i], exp_ty, &ap, &dp);
        int32_t off_a = emit_const_i64(em, (int64_t)i * pb);
        int32_t slot_a = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", slot_a, args_arr, off_a);
        sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", ap, slot_a, pb);

        int32_t off_d = emit_const_i64(em, (int64_t)i * 8);
        int32_t slot_d = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", slot_d, descs_arr, off_d);
        sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", dp, slot_d);
    }

    int32_t ret_slot = -1;
    if (has_returns) {
        if (!ret_ty || ret_ty->kind == TY_UNKNOWN) {
            ret_ty = pl1_new_type(em->a, TY_PTR);
        }
        pl1_compute_layout(em->cc, ret_ty);
        int64_t rsz = ret_ty->size_bytes > 0 ? ret_ty->size_bytes : 16;
        if (ret_ty->is_star_len) rsz = 516;
        ret_slot = hoist_alloca_bytes(em, rsz, 8);
        int32_t off_a = emit_const_i64(em, (int64_t)nargs * pb);
        int32_t slot_a = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", slot_a, args_arr, off_a);
        sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", ret_slot, slot_a, pb);

        int32_t off_d = emit_const_i64(em, (int64_t)nargs * 8);
        int32_t slot_d = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", slot_d, descs_arr, off_d);
        int32_t rd = emit_const_i64(em, ret_ty->is_star_len ? 512 : ret_ty->c_len);
        sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", rd, slot_d);
    }

    int32_t nargs_r = emit_const_i32(em, total_slots);
    if (is_indirect) {
        emit_pl1_call_indirect(em, ind_fn, ind_env, args_arr, descs_arr, nargs_r);
    } else {
        emit_pl1_call_direct(em, direct_mangled, direct_env, args_arr, descs_arr, nargs_r);
    }

    if (has_returns && !is_stmt_call) {
        LVal rlv;
        memset(&rlv, 0, sizeof(rlv));
        rlv.ptr_reg = ret_slot;
        rlv.bit_off_reg = -1;
        rlv.len_reg = -1;
        rlv.ty = ret_ty;
        rlv.is_varying = ret_ty->is_varying;
        rlv.const_len = ret_ty->is_star_len ? 512 : ret_ty->c_len;
        res = emit_load_lval(em, rlv);
    }
    return res;
}

/* ========================================================================= */
/* Expression Emission                                                       */
/* ========================================================================= */

static RVal emit_expr(Emitter *em, Expr *e) {
    RVal r;
    memset(&r, 0, sizeof(r));
    r.reg2 = -1;
    r.len_reg = -1;
    if (!e) { r.kind = VK_I32; r.reg = emit_const_i32(em, 0); return r; }

    switch (e->kind) {
        case EX_INT:
            if (e->ival >= -2147483648LL && e->ival <= 2147483647LL) {
                r.kind = VK_I32;
                r.reg = emit_const_i32(em, (int32_t)e->ival);
            } else {
                r.kind = VK_I64;
                r.reg = emit_const_i64(em, e->ival);
            }
            return r;

        case EX_FLOAT:
            r.kind = VK_F64;
            r.reg = emit_const_f64(em, e->fval);
            return r;

        case EX_STR: {
            const char *sym = emit_rodata_bytes(em, (const uint8_t *)e->sval, e->slen, 1);
            int32_t p = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = addr @%s\n", p, sym);
            r.kind = VK_CHAR;
            r.reg = p;
            r.const_len = (int64_t)e->slen;
            return r;
        }

        case EX_BIT: {
            const char *sym = emit_rodata_bits(em, e->sval, e->slen);
            int32_t p = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = addr @%s\n", p, sym);
            r.kind = VK_BIT;
            r.reg = p;
            r.const_off = 0;
            r.const_len = (int64_t)e->slen;
            return r;
        }

        case EX_PAREN:
            return emit_expr(em, e->lhs);

        case EX_IDENT: {
            Sym *s = pl1_scope_lookup(em->cur_scope, e->sval);
            if (s) {
                if (s->sc == SC_BUILTIN) {
                    return emit_builtin_call(em, s->name, NULL, 0);
                }
                if (s->sc == SC_ENTRY_EXT && !s->is_entry_var) {
                    /* Could be 0-arg function call or entry constant value!
                       In Multics PL/I, passing `parse_error` as value (e.g. `util_abort = parse_error;`)
                       yields an ENTRY value unless it has `returns(...)` and no args?
                       Wait: `null` is SC_BUILTIN; `pl1_stat_$util_abort = parse_error;` has `parse_error` with NO returns! */
                    if (s->has_returns) {
                        return emit_proc_call(em, e, NULL, 0, false);
                    }
                    declare_extern_pl1_proc(em, s->mangled);
                    int32_t fp = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = addr @%s\n", fp, s->mangled);
                    r.kind = VK_ENTRY;
                    r.reg = fp;
                    r.reg2 = emit_const_null(em);
                    return r;
                }
                if (s->sc == SC_ENTRY_INT) {
                    if (s->has_returns) {
                        return emit_proc_call(em, e, NULL, 0, false);
                    }
                    int32_t fp = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = addr @%s\n", fp, s->mangled);
                    r.kind = VK_ENTRY;
                    r.reg = fp;
                    r.reg2 = emit_frame_for_scope(em, s->owner_scope->proc_scope);
                    return r;
                }
                if (s->sc == SC_LABEL_CONST) {
                    int32_t lid = 0;
                    lookup_pir_label(em, s->name, false, 0, &lid);
                    r.kind = VK_LABEL;
                    r.reg = emit_frame_for_scope(em, s->owner_scope->proc_scope);
                    r.reg2 = emit_const_i32(em, lid);
                    return r;
                }
                LVal lv = emit_sym_lval(em, s);
                return emit_load_lval(em, lv);
            }
            if (is_builtin_name(e->sval)) {
                return emit_builtin_call(em, e->sval, NULL, 0);
            }
            LVal lv = emit_lval(em, e);
            return emit_load_lval(em, lv);
        }

        case EX_QUAL:
        case EX_PTR_QUAL: {
            LVal lv = emit_lval(em, e);
            return emit_load_lval(em, lv);
        }

        case EX_CALL: {
            if (e->lhs && e->lhs->kind == EX_IDENT) {
                Sym *s = pl1_scope_lookup(em->cur_scope, e->lhs->sval);
                if (s && s->sc == SC_BUILTIN) {
                    return emit_builtin_call(em, s->name, e->args, e->nargs);
                }
                if (!s && is_builtin_name(e->lhs->sval)) {
                    return emit_builtin_call(em, e->lhs->sval, e->args, e->nargs);
                }
                if (s && s->ty && s->ty->ndims > 0) {
                    LVal lv = emit_lval(em, e);
                    return emit_load_lval(em, lv);
                }
                if (!s) {
                    /* Check if partially-qualified arrayed struct member (e.g. `hash_table(k)`) */
                    for (Scope *sc = em->cur_scope; sc != NULL; sc = sc->parent) {
                        for (int32_t k = 0; k < sc->nsyms; k++) {
                            Sym *cand = sc->syms[k];
                            if (cand->ty && cand->ty->kind == TY_STRUCT) {
                                int64_t bo = 0;
                                Sym *m = pl1_resolve_member(em->cur_scope, cand->ty, e->lhs->sval, &bo);
                                if (m && m->ty && m->ty->ndims > 0) {
                                    LVal lv = emit_lval(em, e);
                                    return emit_load_lval(em, lv);
                                }
                            }
                        }
                    }
                }
                /* Function call! */
                return emit_proc_call(em, e->lhs, e->args, e->nargs, false);
            }
            /* Check if subscripting an array member or calling an entry member */
            LVal lv = emit_lval(em, e->lhs);
            if (lv.ty && lv.ty->ndims > 0) {
                LVal slv = apply_subscripts_lval(em, lv, e->args, e->nargs);
                return emit_load_lval(em, slv);
            }
            return emit_proc_call(em, e->lhs, e->args, e->nargs, false);
        }

        case EX_UNOP: {
            RVal v = emit_expr(em, e->lhs);
            if (e->uop == UOP_POS) return v;
            if (e->uop == UOP_NEG) {
                if (v.kind == VK_F64 || v.kind == VK_F32) {
                    int32_t f = coerce_to_f64(em, v);
                    int32_t q = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = fneg.f64 %%v%d\n", q, f);
                    r.kind = VK_F64; r.reg = q;
                } else {
                    int32_t iv = coerce_to_i64(em, v);
                    int32_t q = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = neg.i64 %%v%d\n", q, iv);
                    r.kind = VK_I64; r.reg = q;
                }
                return r;
            }
            if (e->uop == UOP_NOT) {
                if (v.kind == VK_BIT) {
                    int32_t off = v.reg2 >= 0 ? v.reg2 : emit_const_i64(em, v.const_off);
                    int32_t len = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
                    int64_t bytes = (v.const_len > 0 ? (v.const_len + 7) / 8 : 16) + 8;
                    int32_t buf = hoist_alloca_bytes(em, bytes, 4);
                    int32_t z0 = emit_const_i64(em, 0);
                    sb_printf(&em->body_buf, "    call @__pl1_bit_not (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                              buf, z0, v.reg, off, len);
                    r.kind = VK_BIT; r.reg = buf; r.len_reg = len; r.const_len = v.const_len;
                    return r;
                }
                int32_t b = coerce_to_bool_i8(em, v);
                int32_t nb = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", nb, b);
                return make_bit1_from_i8(em, nb);
            }
            return v;
        }

        case EX_BINOP: {
            /* Short-circuit or bitwise & / | on bit strings */
            if (e->bop == BOP_AND || e->bop == BOP_OR) {
                RVal a = emit_expr(em, e->lhs);
                RVal b = emit_expr(em, e->rhs);
                if (a.kind == VK_BIT && b.kind == VK_BIT &&
                    ((a.len_reg >= 0 || a.const_len > 1) || (b.len_reg >= 0 || b.const_len > 1))) {
                    int32_t ao = a.reg2 >= 0 ? a.reg2 : emit_const_i64(em, a.const_off);
                    int32_t al = a.len_reg >= 0 ? a.len_reg : emit_const_i64(em, a.const_len);
                    int32_t bo = b.reg2 >= 0 ? b.reg2 : emit_const_i64(em, b.const_off);
                    int32_t bl = b.len_reg >= 0 ? b.len_reg : emit_const_i64(em, b.const_len);
                    int64_t ml = a.const_len > b.const_len ? a.const_len : b.const_len;
                    if (ml < 64) ml = 64;
                    int32_t buf = hoist_alloca_bytes(em, (ml + 7) / 8 + 8, 4);
                    int32_t z0 = emit_const_i64(em, 0);
                    const char *rt = (e->bop == BOP_AND) ? "__pl1_bit_and" : "__pl1_bit_or";
                    int32_t rl = fresh_reg(em);
                    sb_printf(&em->body_buf,
                              "    %%v%d = call @%s (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                              rl, rt, buf, z0, a.reg, ao, al, b.reg, bo, bl);
                    r.kind = VK_BIT; r.reg = buf; r.len_reg = rl; r.const_len = ml;
                    return r;
                }
                int32_t ba = coerce_to_bool_i8(em, a);
                int32_t bb = coerce_to_bool_i8(em, b);
                int32_t q = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = %s.i8 %%v%d, %%v%d\n",
                          q, e->bop == BOP_AND ? "and" : "or", ba, bb);
                return make_bit1_from_i8(em, q);
            }

            RVal a = emit_expr(em, e->lhs);
            RVal b = emit_expr(em, e->rhs);

            if (e->bop == BOP_CONCAT) {
                if (a.kind == VK_BIT && b.kind == VK_BIT) {
                    int32_t ao = a.reg2 >= 0 ? a.reg2 : emit_const_i64(em, a.const_off);
                    int32_t al = a.len_reg >= 0 ? a.len_reg : emit_const_i64(em, a.const_len);
                    int32_t bo = b.reg2 >= 0 ? b.reg2 : emit_const_i64(em, b.const_off);
                    int32_t bl = b.len_reg >= 0 ? b.len_reg : emit_const_i64(em, b.const_len);
                    int32_t tot = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", tot, al, bl);
                    int64_t clen = (a.const_len > 0 ? a.const_len : 64) + (b.const_len > 0 ? b.const_len : 64);
                    int32_t buf = hoist_alloca_bytes(em, (clen + 7) / 8 + 16, 4);
                    int32_t z0 = emit_const_i64(em, 0);
                    sb_printf(&em->body_buf,
                              "    call @__pl1_bit_concat (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                              buf, z0, a.reg, ao, al, b.reg, bo, bl);
                    r.kind = VK_BIT; r.reg = buf; r.len_reg = tot; r.const_len = clen;
                    return r;
                }
                RVal ca = coerce_to_char(em, a);
                RVal cb = coerce_to_char(em, b);
                int32_t al = ca.len_reg >= 0 ? ca.len_reg : emit_const_i64(em, ca.const_len);
                int32_t bl = cb.len_reg >= 0 ? cb.len_reg : emit_const_i64(em, cb.const_len);
                int32_t tot = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", tot, al, bl);
                /* Allocate dynamically on heap if potentially large, or stack buffer for <= 1024 */
                int32_t buf = fresh_reg(em);
                int32_t sz = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 4\n", sz, tot);
                sb_printf(&em->body_buf, "    %%v%d = call @__pl1_alloc (%%v%d)\n", buf, sz);
                sb_printf(&em->body_buf, "    call @__pl1_char_copy_pad (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                          buf, al, ca.reg, al);
                int32_t p2 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", p2, buf, al);
                sb_printf(&em->body_buf, "    call @__pl1_char_copy_pad (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                          p2, bl, cb.reg, bl);
                r.kind = VK_CHAR; r.reg = buf; r.len_reg = tot;
                return r;
            }

            /* Comparisons */
            if (e->bop >= BOP_EQ && e->bop <= BOP_GE) {
                int32_t cmp_i8;
                if (a.kind == VK_PTR || b.kind == VK_PTR) {
                    int32_t pa = a.kind == VK_PTR ? a.reg : emit_const_null(em);
                    int32_t pb = b.kind == VK_PTR ? b.reg : emit_const_null(em);
                    cmp_i8 = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = %s.ptr %%v%d, %%v%d\n",
                              cmp_i8, e->bop == BOP_EQ ? "cmp_eq" : "cmp_ne", pa, pb);
                } else if (a.kind == VK_LABEL && b.kind == VK_LABEL) {
                    int32_t c1 = fresh_reg(em), c2 = fresh_reg(em), eq = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = cmp_eq.ptr %%v%d, %%v%d\n", c1, a.reg, b.reg);
                    sb_printf(&em->body_buf, "    %%v%d = cmp_eq.i32 %%v%d, %%v%d\n", c2, a.reg2, b.reg2);
                    sb_printf(&em->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", eq, c1, c2);
                    if (e->bop == BOP_NE) {
                        cmp_i8 = fresh_reg(em);
                        sb_printf(&em->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", cmp_i8, eq);
                    } else cmp_i8 = eq;
                } else if (a.kind == VK_ENTRY && b.kind == VK_ENTRY) {
                    cmp_i8 = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = %s.ptr %%v%d, %%v%d\n",
                              cmp_i8, e->bop == BOP_EQ ? "cmp_eq" : "cmp_ne", a.reg, b.reg);
                } else if (a.kind == VK_BIT && b.kind == VK_BIT) {
                    int32_t ao = a.reg2 >= 0 ? a.reg2 : emit_const_i64(em, a.const_off);
                    int32_t al = a.len_reg >= 0 ? a.len_reg : emit_const_i64(em, a.const_len);
                    int32_t bo = b.reg2 >= 0 ? b.reg2 : emit_const_i64(em, b.const_off);
                    int32_t bl = b.len_reg >= 0 ? b.len_reg : emit_const_i64(em, b.const_len);
                    int32_t cr = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = call @__pl1_bit_cmp (%%v%d, %%v%d, %%v%d, %%v%d, %%v%d, %%v%d)\n",
                              cr, a.reg, ao, al, b.reg, bo, bl);
                    const char *op = e->bop == BOP_EQ ? "cmp_eq" : e->bop == BOP_NE ? "cmp_ne" :
                                     e->bop == BOP_LT ? "cmp_lt_s" : e->bop == BOP_LE ? "cmp_le_s" :
                                     e->bop == BOP_GT ? "cmp_gt_s" : "cmp_ge_s";
                    cmp_i8 = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = %s.i32 %%v%d, 0\n", cmp_i8, op, cr);
                } else if (a.kind == VK_CHAR || b.kind == VK_CHAR) {
                    RVal ca = coerce_to_char(em, a);
                    RVal cb = coerce_to_char(em, b);
                    int32_t al = ca.len_reg >= 0 ? ca.len_reg : emit_const_i64(em, ca.const_len);
                    int32_t bl = cb.len_reg >= 0 ? cb.len_reg : emit_const_i64(em, cb.const_len);
                    int32_t cr = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = call @__pl1_char_cmp (%%v%d, %%v%d, %%v%d, %%v%d)\n",
                              cr, ca.reg, al, cb.reg, bl);
                    const char *op = e->bop == BOP_EQ ? "cmp_eq" : e->bop == BOP_NE ? "cmp_ne" :
                                     e->bop == BOP_LT ? "cmp_lt_s" : e->bop == BOP_LE ? "cmp_le_s" :
                                     e->bop == BOP_GT ? "cmp_gt_s" : "cmp_ge_s";
                    cmp_i8 = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = %s.i32 %%v%d, 0\n", cmp_i8, op, cr);
                } else if (a.kind == VK_F64 || a.kind == VK_F32 || b.kind == VK_F64 || b.kind == VK_F32) {
                    int32_t fa = coerce_to_f64(em, a);
                    int32_t fb = coerce_to_f64(em, b);
                    const char *op = e->bop == BOP_EQ ? "fcmp_oeq" : e->bop == BOP_NE ? "fcmp_une" :
                                     e->bop == BOP_LT ? "fcmp_olt" : e->bop == BOP_LE ? "fcmp_ole" :
                                     e->bop == BOP_GT ? "fcmp_ogt" : "fcmp_oge";
                    cmp_i8 = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = %s.f64 %%v%d, %%v%d\n", cmp_i8, op, fa, fb);
                } else {
                    int32_t ia = coerce_to_i64(em, a);
                    int32_t ib = coerce_to_i64(em, b);
                    const char *op = e->bop == BOP_EQ ? "cmp_eq" : e->bop == BOP_NE ? "cmp_ne" :
                                     e->bop == BOP_LT ? "cmp_lt_s" : e->bop == BOP_LE ? "cmp_le_s" :
                                     e->bop == BOP_GT ? "cmp_gt_s" : "cmp_ge_s";
                    cmp_i8 = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = %s.i64 %%v%d, %%v%d\n", cmp_i8, op, ia, ib);
                }
                return make_bit1_from_i8(em, cmp_i8);
            }

            /* Arithmetic: +, -, *, /, ** */
            if (a.kind == VK_F64 || a.kind == VK_F32 || b.kind == VK_F64 || b.kind == VK_F32) {
                int32_t fa = coerce_to_f64(em, a);
                int32_t fb = coerce_to_f64(em, b);
                int32_t q = fresh_reg(em);
                if (e->bop == BOP_POW) {
                    sb_printf(&em->body_buf, "    %%v%d = call @__pl1_pow_f64 (%%v%d, %%v%d)\n", q, fa, fb);
                } else {
                    const char *op = e->bop == BOP_ADD ? "fadd" : e->bop == BOP_SUB ? "fsub" :
                                     e->bop == BOP_MUL ? "fmul" : "fdiv";
                    sb_printf(&em->body_buf, "    %%v%d = %s.f64 %%v%d, %%v%d\n", q, op, fa, fb);
                }
                r.kind = VK_F64; r.reg = q;
                return r;
            }
            int32_t ia = coerce_to_i64(em, a);
            int32_t ib = coerce_to_i64(em, b);
            int32_t q = fresh_reg(em);
            if (e->bop == BOP_POW) {
                sb_printf(&em->body_buf, "    %%v%d = call @__pl1_pow_i64 (%%v%d, %%v%d)\n", q, ia, ib);
            } else {
                const char *op = e->bop == BOP_ADD ? "add" : e->bop == BOP_SUB ? "sub" :
                                 e->bop == BOP_MUL ? "mul" : "div_s";
                sb_printf(&em->body_buf, "    %%v%d = %s.i64 %%v%d, %%v%d\n", q, op, ia, ib);
            }
            r.kind = VK_I64; r.reg = q;
            return r;
        }

        case EX_STAR:
        case EX_REFER:
            r.kind = VK_I32;
            r.reg = emit_const_i32(em, 0);
            return r;
    }
    return r;
}

/* ========================================================================= */
/* Statement Emission                                                        */
/* ========================================================================= */

static void emit_entry_binding(Emitter *em, Stmt *entry_st) {
    int32_t pb = em->cc->ptr_bytes;
    for (int32_t i = 0; i < entry_st->nparams; i++) {
        Sym *ps = pl1_scope_lookup_local(em->cur_proc_scope, entry_st->params[i]);
        if (!ps) continue;
        int32_t off_a = emit_const_i64(em, (int64_t)i * pb);
        int32_t ap_ptr = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%__args, %%v%d\n", ap_ptr, off_a);
        int32_t ap = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.ptr %%v%d, align %d\n", ap, ap_ptr, pb);

        int32_t off_d = emit_const_i64(em, (int64_t)i * 8);
        int32_t dp_ptr = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%__descs, %%v%d\n", dp_ptr, off_d);
        int32_t dp = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 8\n", dp, dp_ptr);

        if (ps->in_frame && em->frame_reg >= 0) {
            int32_t fo = emit_const_i64(em, ps->byte_offset);
            int32_t fp = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", fp, em->frame_reg, fo);
            sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", ap, fp, pb);
            int32_t fod = emit_const_i64(em, ps->byte_offset + pb);
            int32_t fpd = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", fpd, em->frame_reg, fod);
            sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", dp, fpd);
        } else {
            LocalSlot *ls = find_local_slot(em, ps);
            if (ls) {
                if (ls->ptr_reg >= 0) sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", ap, ls->ptr_reg, pb);
                if (ls->desc_reg >= 0) sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", dp, ls->desc_reg);
            }
        }
    }
    /* For any SC_PARAM in this proc NOT listed in entry_st->params (e.g. a variable that is
       a parameter of a secondary entry, used as an auto in this entry), bind its pointer slot
       to a local stack scratch buffer so stores to it don't dereference NULL! */
    for (int32_t i = 0; i < em->cur_proc_scope->nsyms; i++) {
        Sym *ps = em->cur_proc_scope->syms[i];
        if (ps->sc != SC_PARAM) continue;
        bool bound = false;
        for (int32_t j = 0; j < entry_st->nparams; j++) {
            if (str_ieq(entry_st->params[j], ps->name)) {
                bound = true;
                break;
            }
        }
        if (bound) continue;
        int64_t sz = (ps->ty && ps->ty->size_bytes > 0) ? ps->ty->size_bytes : 8;
        int64_t al = (ps->ty && ps->ty->align_bytes > 0) ? ps->ty->align_bytes : 8;
        int32_t scratch = hoist_alloca_bytes(em, sz, al);
        int32_t z0 = emit_const_i64(em, 0);
        if (ps->in_frame && em->frame_reg >= 0) {
            int32_t fo = emit_const_i64(em, ps->byte_offset);
            int32_t fp = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", fp, em->frame_reg, fo);
            sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", scratch, fp, pb);
            int32_t fod = emit_const_i64(em, ps->byte_offset + pb);
            int32_t fpd = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%v%d, %%v%d\n", fpd, em->frame_reg, fod);
            sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", z0, fpd);
        } else {
            LocalSlot *ls = find_local_slot(em, ps);
            if (ls) {
                if (ls->ptr_reg >= 0) sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", scratch, ls->ptr_reg, pb);
                if (ls->desc_reg >= 0) sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", z0, ls->desc_reg);
            }
        }
    }
    if (entry_st->has_returns) {
        int32_t off_a = emit_const_i64(em, (int64_t)entry_st->nparams * pb);
        int32_t ap_ptr = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%__args, %%v%d\n", ap_ptr, off_a);
        int32_t ap = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.ptr %%v%d, align %d\n", ap, ap_ptr, pb);
        sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", ap, em->ret_ptr_slot, pb);

        int32_t off_d = emit_const_i64(em, (int64_t)entry_st->nparams * 8);
        int32_t dp_ptr = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = ptr_add.i64 %%__descs, %%v%d\n", dp_ptr, off_d);
        int32_t dp = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 8\n", dp, dp_ptr);
        sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", dp, em->ret_desc_slot);
    }
}

static void emit_do_iter_body(Emitter *em, Stmt *st, int32_t end_lbl) {
    /* Emit the loop body ONCE so labels inside `do v = spec1, spec2;` are never duplicated,
       and store all loop control state (to, by, spec_idx) in hoisted entry-block allocas
       so SSA dominance holds even across gotos or invokes inside the loop! */
    int32_t nspecs = st->ndo_specs;
    if (nspecs <= 0) return;

    int32_t spec_slot = hoist_alloca_scalar(em, "i32", 4);
    int32_t to_slot = hoist_alloca_scalar(em, "i64", 8);
    int32_t by_slot = hoist_alloca_scalar(em, "i64", 8);

    int32_t lbody = fresh_lbl(em);
    int32_t lafter_body = fresh_lbl(em);
    int32_t spec_init_lbl[32];
    int32_t spec_step_lbl[32];
    int32_t spec_hdr_lbl[32];
    if (nspecs > 32) nspecs = 32;
    for (int32_t s = 0; s < nspecs; s++) {
        spec_init_lbl[s] = fresh_lbl(em);
        spec_hdr_lbl[s] = fresh_lbl(em);
        spec_step_lbl[s] = fresh_lbl(em);
    }

    sb_printf(&em->body_buf, "    jmp L%d\n", spec_init_lbl[0]);
    em->block_terminated = true;

    /* Per-spec init, condition header, and step blocks */
    for (int32_t s = 0; s < nspecs; s++) {
        DoSpec *sp = &st->do_specs[s];
        int32_t next_target = (s + 1 < nspecs) ? spec_init_lbl[s + 1] : end_lbl;

        emit_label(em, spec_init_lbl[s]);
        int32_t sid = emit_const_i32(em, s);
        sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 4\n", sid, spec_slot);
        RVal init_v = emit_expr(em, sp->init);
        LVal var_lv0 = emit_lval(em, st->do_var);
        emit_store_lval(em, var_lv0, init_v);

        bool has_to = (sp->to != NULL);
        if (has_to) {
            int32_t tr = coerce_to_i64(em, emit_expr(em, sp->to));
            sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", tr, to_slot);
        }
        if (sp->by) {
            int32_t br = coerce_to_i64(em, emit_expr(em, sp->by));
            sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", br, by_slot);
        } else if (has_to) {
            int32_t one = emit_const_i64(em, 1);
            sb_printf(&em->body_buf, "    store.i64 %%v%d, %%v%d, align 8\n", one, by_slot);
        }

        /* Header check */
        emit_label(em, spec_hdr_lbl[s]);
        if (has_to) {
            LVal var_lv = emit_lval(em, st->do_var);
            RVal cur_v = emit_load_lval(em, var_lv);
            int32_t cur64 = coerce_to_i64(em, cur_v);
            int32_t to_v = fresh_reg(em), by_v = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 8\n", to_v, to_slot);
            sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 8\n", by_v, by_slot);
            int32_t by_neg = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = cmp_lt_s.i64 %%v%d, 0\n", by_neg, by_v);
            int32_t le_c = fresh_reg(em), ge_c = fresh_reg(em), ok = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = cmp_le_s.i64 %%v%d, %%v%d\n", le_c, cur64, to_v);
            sb_printf(&em->body_buf, "    %%v%d = cmp_ge_s.i64 %%v%d, %%v%d\n", ge_c, cur64, to_v);
            sb_printf(&em->body_buf, "    %%v%d = select.i8 %%v%d, %%v%d, %%v%d\n", ok, by_neg, ge_c, le_c);
            int32_t lchk = fresh_lbl(em);
            sb_printf(&em->body_buf, "    br %%v%d, L%d, L%d\n", ok, lchk, next_target);
            em->block_terminated = true;
            emit_label(em, lchk);
        }
        if (sp->while_cond) {
            int32_t wc = coerce_to_bool_i8(em, emit_expr(em, sp->while_cond));
            sb_printf(&em->body_buf, "    br %%v%d, L%d, L%d\n", wc, lbody, next_target);
            em->block_terminated = true;
        } else {
            sb_printf(&em->body_buf, "    jmp L%d\n", lbody);
            em->block_terminated = true;
        }

        /* Step block (reached after lbody finishes for spec s) */
        emit_label(em, spec_step_lbl[s]);
        if (!sp->to && !sp->by && !sp->repeat && !sp->while_cond && !sp->until_cond) {
            sb_printf(&em->body_buf, "    jmp L%d\n", next_target);
            em->block_terminated = true;
        } else {
            if (sp->until_cond) {
                int32_t uc = coerce_to_bool_i8(em, emit_expr(em, sp->until_cond));
                int32_t lcont = fresh_lbl(em);
                sb_printf(&em->body_buf, "    br %%v%d, L%d, L%d\n", uc, next_target, lcont);
                em->block_terminated = true;
                emit_label(em, lcont);
            }
            if (sp->repeat) {
                RVal rv = emit_expr(em, sp->repeat);
                LVal var_lv = emit_lval(em, st->do_var);
                emit_store_lval(em, var_lv, rv);
            } else if (has_to || sp->by) {
                LVal var_lv = emit_lval(em, st->do_var);
                RVal cur_v = emit_load_lval(em, var_lv);
                int32_t cur64 = coerce_to_i64(em, cur_v);
                int32_t by_v = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 8\n", by_v, by_slot);
                int32_t nxt = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", nxt, cur64, by_v);
                RVal nv; memset(&nv, 0, sizeof(nv)); nv.kind = VK_I64; nv.reg = nxt;
                emit_store_lval(em, var_lv, nv);
            }
            sb_printf(&em->body_buf, "    jmp L%d\n", spec_hdr_lbl[s]);
            em->block_terminated = true;
        }
    }

    /* Single shared loop body! */
    emit_label(em, lbody);
    for (int32_t i = 0; i < st->nbody; i++) emit_stmt(em, st->body[i]);
    if (!em->block_terminated) {
        sb_printf(&em->body_buf, "    jmp L%d\n", lafter_body);
        em->block_terminated = true;
    }

    /* Dispatch from end of body back to active spec's step block */
    emit_label(em, lafter_body);
    if (nspecs == 1) {
        sb_printf(&em->body_buf, "    jmp L%d\n", spec_step_lbl[0]);
        em->block_terminated = true;
    } else {
        int32_t cur_s = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.i32 %%v%d, align 4\n", cur_s, spec_slot);
        sb_printf(&em->body_buf, "    switch.i32 %%v%d, L%d\n", cur_s, end_lbl);
        for (int32_t s = 0; s < nspecs; s++) {
            sb_printf(&em->body_buf, "        .case %d, L%d\n", s, spec_step_lbl[s]);
        }
        sb_printf(&em->body_buf, "    .endswitch\n");
        em->block_terminated = true;
    }
}

static void emit_stmt(Emitter *em, Stmt *st) {
    if (!st) return;

    /* Emit any statement label prefixes (except on ST_PROC / ST_ENTRY) */
    if (st->kind != ST_PROC && st->kind != ST_ENTRY) {
        for (int32_t i = 0; i < st->nlabels; i++) {
            int32_t pl = lookup_pir_label(em, st->labels[i].name, st->labels[i].has_sub,
                                          st->labels[i].sub_val, NULL);
            emit_label(em, pl);
        }
    }

    switch (st->kind) {
        case ST_NULL:
        case ST_DCL:
        case ST_PROC:   /* Nested procs are emitted separately */
        case ST_ON:
        case ST_REVERT:
        case ST_SIGNAL:
            return;

        case ST_ENTRY: {
            /* Jump target for secondary entry dispatch! */
            char ename[64];
            snprintf(ename, sizeof(ename), "__entry_%d", st->entry_idx);
            int32_t pl = lookup_pir_label(em, arena_strdup(em->a, ename, strlen(ename)), false, 0, NULL);
            emit_label(em, pl);
            /* Bind entry's parameters ONLY when entered through this entry!
               Wait: if control falls through into ST_ENTRY from above, we skip binding.
               So we emit a fallthrough jump over the binding block! */
            int32_t skip_lbl = fresh_lbl(em);
            int32_t bind_lbl = fresh_lbl(em);
            /* Rewrite: the label `__entry_K` is BEFORE fallthrough, wait — simpler:
               `jmp skip_lbl; bind_lbl: <bind>; skip_lbl:` and switch targets `bind_lbl`! */
            /* Actually let's use `__entry_bind_K` for the switch target! */
            sb_printf(&em->body_buf, "    jmp L%d\n", skip_lbl);
            em->block_terminated = true;
            char bname[64];
            snprintf(bname, sizeof(bname), "__entry_bind_%d", st->entry_idx);
            int32_t bl = lookup_pir_label(em, arena_strdup(em->a, bname, strlen(bname)), false, 0, NULL);
            emit_label(em, bl);
            emit_entry_binding(em, st);
            if (st->has_returns && st->ret_ty) em->cur_ret_ty = st->ret_ty;
            emit_label(em, skip_lbl);
            (void)bind_lbl;
            return;
        }

        case ST_BEGIN: {
            Scope *saved = em->cur_scope;
            em->cur_scope = st->scope;
            /* Allocate & initialize BEGIN-block local variables */
            for (int32_t i = 0; i < st->scope->nsyms; i++) {
                Sym *s = st->scope->syms[i];
                if (s->sc == SC_AUTO && !find_local_slot(em, s)) {
                    LocalSlot *ls = add_local_slot(em, s);
                    int64_t sz = s->ty->size_bytes > 0 ? s->ty->size_bytes : 8;
                    int64_t al = s->ty->align_bytes > 0 ? s->ty->align_bytes : 4;
                    ls->ptr_reg = hoist_alloca_bytes(em, sz, al);
                    int32_t z0 = emit_const_i32(em, 0);
                    int32_t z8 = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = trunc.i8 %%v%d\n", z8, z0);
                    int32_t szr = emit_const_i64(em, sz);
                    sb_printf(&em->body_buf, "    memset %%v%d, %%v%d, %%v%d, align 1\n", ls->ptr_reg, z8, szr);
                    if (s->has_init && s->ninit == 1) {
                        LVal lv = emit_sym_lval(em, s);
                        emit_store_lval(em, lv, emit_expr(em, s->init_vals[0]));
                    }
                }
            }
            for (int32_t i = 0; i < st->nbody; i++) emit_stmt(em, st->body[i]);
            em->cur_scope = saved;
            return;
        }

        case ST_DO_SIMPLE: {
            int32_t end_lbl = fresh_lbl(em);
            if (em->nloops < 32) {
                em->loops[em->nloops].label_name = st->nlabels > 0 ? st->labels[0].name : NULL;
                em->loops[em->nloops].break_lbl = end_lbl;
                em->nloops++;
            }
            for (int32_t i = 0; i < st->nbody; i++) emit_stmt(em, st->body[i]);
            if (em->nloops > 0) em->nloops--;
            emit_label(em, end_lbl);
            return;
        }

        case ST_DO_WHILE: {
            int32_t lhdr = fresh_lbl(em);
            int32_t lbody = fresh_lbl(em);
            int32_t lend = fresh_lbl(em);
            if (em->nloops < 32) {
                em->loops[em->nloops].label_name = st->nlabels > 0 ? st->labels[0].name : NULL;
                em->loops[em->nloops].break_lbl = lend;
                em->nloops++;
            }
            emit_label(em, lhdr);
            int32_t c = coerce_to_bool_i8(em, emit_expr(em, st->cond));
            sb_printf(&em->body_buf, "    br %%v%d, L%d, L%d\n", c, lbody, lend);
            em->block_terminated = true;
            emit_label(em, lbody);
            for (int32_t i = 0; i < st->nbody; i++) emit_stmt(em, st->body[i]);
            if (!em->block_terminated) {
                sb_printf(&em->body_buf, "    jmp L%d\n", lhdr);
                em->block_terminated = true;
            }
            if (em->nloops > 0) em->nloops--;
            emit_label(em, lend);
            return;
        }

        case ST_DO_ITER: {
            int32_t lend = fresh_lbl(em);
            if (em->nloops < 32) {
                em->loops[em->nloops].label_name = st->nlabels > 0 ? st->labels[0].name : NULL;
                em->loops[em->nloops].break_lbl = lend;
                em->nloops++;
            }
            emit_do_iter_body(em, st, lend);
            if (em->nloops > 0) em->nloops--;
            emit_label(em, lend);
            return;
        }

        case ST_IF: {
            emit_dead_block_if_needed(em);
            int32_t c = coerce_to_bool_i8(em, emit_expr(em, st->cond));
            int32_t lthen = fresh_lbl(em);
            int32_t lelse = st->else_stmt ? fresh_lbl(em) : -1;
            int32_t lend = fresh_lbl(em);
            sb_printf(&em->body_buf, "    br %%v%d, L%d, L%d\n", c, lthen, lelse >= 0 ? lelse : lend);
            em->block_terminated = true;
            emit_label(em, lthen);
            emit_stmt(em, st->then_stmt);
            if (!em->block_terminated) {
                sb_printf(&em->body_buf, "    jmp L%d\n", lend);
                em->block_terminated = true;
            }
            if (st->else_stmt) {
                emit_label(em, lelse);
                emit_stmt(em, st->else_stmt);
                if (!em->block_terminated) {
                    sb_printf(&em->body_buf, "    jmp L%d\n", lend);
                    em->block_terminated = true;
                }
            }
            emit_label(em, lend);
            return;
        }

        case ST_ASSIGN: {
            emit_dead_block_if_needed(em);
            RVal rv = emit_expr(em, st->rhs);
            for (int32_t i = 0; i < st->nlhs; i++) {
                LVal lv = emit_lval(em, st->lhs_list[i]);
                emit_store_lval(em, lv, rv);
            }
            return;
        }

        case ST_CALL: {
            emit_dead_block_if_needed(em);
            if (st->expr->kind == EX_CALL) {
                emit_proc_call(em, st->expr->lhs, st->expr->args, st->expr->nargs, true);
            } else {
                emit_proc_call(em, st->expr, NULL, 0, true);
            }
            return;
        }

        case ST_RETURN: {
            emit_dead_block_if_needed(em);
            if (st->expr && (em->cur_ret_ty || em->cur_proc_scope->owner->has_returns)) {
                RVal rv = emit_expr(em, st->expr);
                int32_t rp = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = load.ptr %%v%d, align %d\n",
                          rp, em->ret_ptr_slot, em->cc->ptr_bytes);
                Type *rty = em->cur_ret_ty ? em->cur_ret_ty : em->cur_proc_scope->owner->ret_ty;
                if (!rty) rty = pl1_new_type(em->a, TY_PTR);
                LVal rlv;
                memset(&rlv, 0, sizeof(rlv));
                rlv.ptr_reg = rp;
                rlv.bit_off_reg = -1;
                rlv.len_reg = -1;
                rlv.ty = rty;
                rlv.is_varying = rty->is_varying;
                rlv.const_len = rty->c_len;
                if (rty->is_star_len) {
                    int32_t rd = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = load.i64 %%v%d, align 8\n", rd, em->ret_desc_slot);
                    rlv.len_reg = rd;
                }
                emit_store_lval(em, rlv, rv);
            }
            sb_printf(&em->body_buf, "    ret\n");
            em->block_terminated = true;
            return;
        }

        case ST_GOTO: {
            emit_dead_block_if_needed(em);
            if (st->expr->kind == EX_IDENT) {
                Sym *ls = pl1_scope_lookup(em->cur_scope, st->expr->sval);
                if (ls && ls->sc == SC_LABEL_CONST) {
                    if (ls->owner_scope->proc_scope == em->cur_proc_scope) {
                        int32_t pl = lookup_pir_label(em, ls->name, false, 0, NULL);
                        sb_printf(&em->body_buf, "    jmp L%d\n", pl);
                        em->block_terminated = true;
                        return;
                    }
                    /* Non-local goto to enclosing proc's label constant! */
                    int32_t tgt_fr = emit_frame_for_scope(em, ls->owner_scope->proc_scope);
                    int32_t lid = emit_const_i32(em, ls->label_id);
                    int32_t ex = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = call @__pl1_make_goto_exn (%%v%d, %%v%d)\n",
                              ex, tgt_fr, lid);
                    sb_printf(&em->body_buf, "    resume %%v%d\n", ex);
                    em->block_terminated = true;
                    return;
                }
                if (ls && (ls->is_label_var || (ls->ty && ls->ty->kind == TY_LABEL))) {
                    /* Goto label variable! */
                    LVal llv = emit_sym_lval(em, ls);
                    RVal lv = emit_load_lval(em, llv);
                    if (em->frame_reg >= 0 && em->dispatch_lbl >= 0) {
                        int32_t is_local = fresh_reg(em);
                        sb_printf(&em->body_buf, "    %%v%d = cmp_eq.ptr %%v%d, %%v%d\n",
                                  is_local, lv.reg, em->frame_reg);
                        int32_t lloc = fresh_lbl(em), lrem = fresh_lbl(em);
                        sb_printf(&em->body_buf, "    br %%v%d, L%d, L%d\n", is_local, lloc, lrem);
                        em->block_terminated = true;
                        emit_label(em, lloc);
                        sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 4\n", lv.reg2, em->dispatch_id_slot);
                        sb_printf(&em->body_buf, "    jmp L%d\n", em->dispatch_lbl);
                        em->block_terminated = true;
                        emit_label(em, lrem);
                    }
                    int32_t ex = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = call @__pl1_make_goto_exn (%%v%d, %%v%d)\n",
                              ex, lv.reg, lv.reg2);
                    sb_printf(&em->body_buf, "    resume %%v%d\n", ex);
                    em->block_terminated = true;
                    return;
                }
                /* Forward label in current proc */
                int32_t pl = lookup_pir_label(em, st->expr->sval, false, 0, NULL);
                sb_printf(&em->body_buf, "    jmp L%d\n", pl);
                em->block_terminated = true;
                return;
            }
            if (st->expr->kind == EX_CALL && st->expr->lhs->kind == EX_IDENT && st->expr->nargs == 1) {
                /* Label array jump: `goto action(i);`! */
                const char *arr_nm = st->expr->lhs->sval;
                Sym *ls = pl1_scope_lookup(em->cur_scope, arr_nm);
                int32_t idx32 = coerce_to_i32(em, emit_expr(em, st->expr->args[0]));
                int32_t def_lbl = fresh_lbl(em);
                if (ls && ls->is_label_arr) {
                    sb_printf(&em->body_buf, "    switch.i32 %%v%d, L%d\n", idx32, def_lbl);
                    for (int32_t m = 0; m < em->nlbl_map; m++) {
                        if (em->lbl_map[m].has_sub && strcmp(em->lbl_map[m].name, arr_nm) == 0) {
                            sb_printf(&em->body_buf, "        .case %lld, L%d\n",
                                      (long long)em->lbl_map[m].sub_val, em->lbl_map[m].pir_lbl);
                        }
                    }
                    sb_printf(&em->body_buf, "    .endswitch\n");
                    em->block_terminated = true;
                    emit_label(em, def_lbl);
                    sb_printf(&em->body_buf, "    trap\n");
                    em->block_terminated = true;
                    return;
                }
            }
            /* General label expression */
            RVal lv = emit_expr(em, st->expr);
            int32_t ex = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_make_goto_exn (%%v%d, %%v%d)\n",
                      ex, lv.reg, lv.reg2);
            sb_printf(&em->body_buf, "    resume %%v%d\n", ex);
            em->block_terminated = true;
            return;
        }

        case ST_LEAVE: {
            emit_dead_block_if_needed(em);
            int32_t target = -1;
            if (st->expr && st->expr->kind == EX_IDENT) {
                for (int32_t i = em->nloops - 1; i >= 0; i--) {
                    if (em->loops[i].label_name && strcmp(em->loops[i].label_name, st->expr->sval) == 0) {
                        target = em->loops[i].break_lbl;
                        break;
                    }
                }
            } else if (em->nloops > 0) {
                target = em->loops[em->nloops - 1].break_lbl;
            }
            if (target >= 0) {
                sb_printf(&em->body_buf, "    jmp L%d\n", target);
                em->block_terminated = true;
            }
            return;
        }

        case ST_STOP: {
            emit_dead_block_if_needed(em);
            int32_t z = emit_const_i32(em, 0);
            sb_printf(&em->body_buf, "    call @__pl1_host_exit (%%v%d)\n", z);
            sb_printf(&em->body_buf, "    unreachable\n");
            em->block_terminated = true;
            return;
        }

        case ST_ALLOC: {
            emit_dead_block_if_needed(em);
            Sym *vs = (st->alloc_var && st->alloc_var->kind == EX_IDENT)
                      ? pl1_scope_lookup(em->cur_scope, st->alloc_var->sval) : NULL;
            Type *ty = vs ? vs->ty : NULL;
            int64_t base_sz = (ty && ty->size_bytes > 0) ? ty->size_bytes : 16;
            int32_t sz_reg = emit_const_i64(em, base_sz);

            /* Check for trailing `refer` member in struct! */
            Sym *refer_fld = NULL;
            int32_t refer_cnt_reg = -1;
            if (ty && ty->kind == TY_STRUCT && ty->nfields > 0) {
                Sym *last = ty->fields[ty->nfields - 1];
                if (last->ty && last->ty->has_refer) {
                    refer_fld = last;
                    if (last->ty->ndims > 0 && last->ty->dims[0].hi) {
                        refer_cnt_reg = coerce_to_i64(em, emit_expr(em, last->ty->dims[0].hi));
                        int64_t esz = last->ty->dims[0].stride_bits / 8;
                        if (esz <= 0) esz = em->cc->ptr_bytes;
                        int32_t eszr = emit_const_i64(em, esz);
                        int32_t extra = fresh_reg(em);
                        sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, %%v%d\n", extra, refer_cnt_reg, eszr);
                        int32_t tot = fresh_reg(em);
                        sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", tot, sz_reg, extra);
                        sz_reg = tot;
                    } else if (last->ty->len_expr) {
                        refer_cnt_reg = coerce_to_i64(em, emit_expr(em, last->ty->len_expr));
                        int32_t extra = refer_cnt_reg;
                        if (last->ty->kind == TY_BIT) {
                            int32_t t1 = fresh_reg(em);
                            sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 7\n", t1, refer_cnt_reg);
                            extra = fresh_reg(em);
                            sb_printf(&em->body_buf, "    %%v%d = div_s.i64 %%v%d, 8\n", extra, t1);
                        }
                        int32_t tot = fresh_reg(em);
                        sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, %%v%d\n", tot, sz_reg, extra);
                        sz_reg = tot;
                    }
                }
            } else if (ty && ty->kind == TY_CHAR && ty->len_expr) {
                sz_reg = coerce_to_i64(em, emit_expr(em, ty->len_expr));
            } else if (ty && ty->kind == TY_BIT && ty->len_expr) {
                int32_t lr = coerce_to_i64(em, emit_expr(em, ty->len_expr));
                int32_t t1 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 7\n", t1, lr);
                sz_reg = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = div_s.i64 %%v%d, 8\n", sz_reg, t1);
            } else if (ty && ty->ndims > 0) {
                bool dyn_dims = false;
                for (int32_t d = 0; d < ty->ndims; d++) {
                    if ((ty->dims[d].hi && ty->dims[d].hi->kind != EX_INT) ||
                        (ty->dims[d].lo && ty->dims[d].lo->kind != EX_INT)) {
                        dyn_dims = true;
                    }
                }
                if (dyn_dims) {
                    int32_t cnt_reg = emit_const_i64(em, 1);
                    for (int32_t d = 0; d < ty->ndims; d++) {
                        int32_t hi_r = ty->dims[d].hi ? coerce_to_i64(em, emit_expr(em, ty->dims[d].hi))
                                                      : emit_const_i64(em, ty->dims[d].c_hi);
                        int32_t lo_r = ty->dims[d].lo ? coerce_to_i64(em, emit_expr(em, ty->dims[d].lo))
                                                      : emit_const_i64(em, ty->dims[d].c_lo);
                        int32_t diff = fresh_reg(em);
                        sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, %%v%d\n", diff, hi_r, lo_r);
                        int32_t ext = fresh_reg(em);
                        sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 1\n", ext, diff);
                        int32_t prod = fresh_reg(em);
                        sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, %%v%d\n", prod, cnt_reg, ext);
                        cnt_reg = prod;
                    }
                    int64_t esz = ty->dims[ty->ndims - 1].stride_bits / 8;
                    if (esz <= 0) esz = 4;
                    int32_t esz_r = emit_const_i64(em, esz);
                    sz_reg = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, %%v%d\n", sz_reg, cnt_reg, esz_r);
                }
            }

            int32_t area_reg = emit_const_null(em);
            if (st->alloc_in) {
                /* Area variable holds pointer to Pl1Area handle!
                   Wait: in `tree_manager.pl1`, `tree_area area based(pl1_stat_$tree_area_ptr);`
                   so `pl1_stat_$tree_area_ptr` IS the Pl1Area handle returned by `define_area_`! */
                LVal alv = emit_lval(em, st->alloc_in);
                area_reg = alv.ptr_reg;
            }
            int32_t p = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_area_alloc (%%v%d, %%v%d)\n",
                      p, area_reg, sz_reg);

            /* Initialize the refer target field inside the newly allocated struct! */
            if (refer_fld && refer_fld->ty->refer_expr && refer_cnt_reg >= 0) {
                const char *rfield = NULL;
                if (refer_fld->ty->refer_expr->kind == EX_QUAL) rfield = refer_fld->ty->refer_expr->field;
                else if (refer_fld->ty->refer_expr->kind == EX_IDENT) rfield = refer_fld->ty->refer_expr->sval;
                if (rfield) {
                    LVal slv;
                    memset(&slv, 0, sizeof(slv));
                    slv.ptr_reg = p;
                    slv.bit_off_reg = -1;
                    slv.len_reg = -1;
                    slv.ty = ty;
                    LVal flv = apply_member_lval(em, slv, rfield);
                    RVal cnt_v;
                    memset(&cnt_v, 0, sizeof(cnt_v));
                    cnt_v.kind = VK_I64;
                    cnt_v.reg = refer_cnt_reg;
                    emit_store_lval(em, flv, cnt_v);
                }
            }

            /* Store allocated pointer into `set(ptr)` or implicit `based(ptr)` */
            RVal pv;
            memset(&pv, 0, sizeof(pv));
            pv.kind = VK_PTR;
            pv.reg = p;
            if (st->alloc_set) {
                LVal slv = emit_lval(em, st->alloc_set);
                emit_store_lval(em, slv, pv);
            } else if (vs && vs->based_ptr) {
                LVal slv = emit_lval(em, vs->based_ptr);
                emit_store_lval(em, slv, pv);
            }
            return;
        }

        case ST_FREE:
            /* Arena memory is freed cleanly on release_area_ */
            return;

        case ST_PUT: {
            emit_dead_block_if_needed(em);
            if (st->io_skip) {
                int32_t lines = st->io_skip_expr ? coerce_to_i32(em, emit_expr(em, st->io_skip_expr))
                                                 : emit_const_i32(em, 1);
                sb_printf(&em->body_buf, "    call @__pl1_put_skip (%%v%d)\n", lines);
            }
            for (int32_t i = 0; i < st->nio_items; i++) {
                if (st->io_list) {
                    sb_printf(&em->body_buf, "    call @__pl1_put_list_sep ()\n");
                }
                RVal v = emit_expr(em, st->io_items[i]);
                if (v.kind == VK_CHAR) {
                    int32_t l = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
                    sb_printf(&em->body_buf, "    call @__pl1_put_str (%%v%d, %%v%d)\n", v.reg, l);
                } else if (v.kind == VK_BIT) {
                    int32_t o = v.reg2 >= 0 ? v.reg2 : emit_const_i64(em, v.const_off);
                    int32_t l = v.len_reg >= 0 ? v.len_reg : emit_const_i64(em, v.const_len);
                    sb_printf(&em->body_buf, "    call @__pl1_put_bit (%%v%d, %%v%d, %%v%d)\n", v.reg, o, l);
                } else if (v.kind == VK_F64 || v.kind == VK_F32) {
                    int32_t f = coerce_to_f64(em, v);
                    sb_printf(&em->body_buf, "    call @__pl1_put_f64 (%%v%d)\n", f);
                } else {
                    int32_t iv = coerce_to_i64(em, v);
                    sb_printf(&em->body_buf, "    call @__pl1_put_i64 (%%v%d)\n", iv);
                }
            }
            sb_printf(&em->body_buf, "    call @__pl1_put_flush ()\n");
            return;
        }

        case ST_GET: {
            emit_dead_block_if_needed(em);
            for (int32_t i = 0; i < st->nio_items; i++) {
                LVal lv = emit_lval(em, st->io_items[i]);
                RVal rv;
                memset(&rv, 0, sizeof(rv));
                rv.reg2 = -1;
                rv.len_reg = -1;
                if (lv.ty && (lv.ty->kind == TY_CHAR || lv.ty->kind == TY_PICTURE)) {
                    int32_t buf = hoist_alloca_bytes(em, 256, 4);
                    int32_t cap = emit_const_i64(em, 256);
                    int32_t n = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = call @__pl1_get_str (%%v%d, %%v%d)\n", n, buf, cap);
                    rv.kind = VK_CHAR; rv.reg = buf; rv.len_reg = n;
                } else if (lv.ty && (lv.ty->kind == TY_FLOAT_BIN || lv.ty->kind == TY_FLOAT_DEC)) {
                    int32_t f = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = call @__pl1_get_f64 ()\n", f);
                    rv.kind = VK_F64; rv.reg = f;
                } else {
                    int32_t iv = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = call @__pl1_get_i64 ()\n", iv);
                    rv.kind = VK_I64; rv.reg = iv;
                }
                emit_store_lval(em, lv, rv);
            }
            return;
        }

        case ST_OPEN:
        case ST_CLOSE:
            return;
    }
}

/* ========================================================================= */
/* Procedure Emission                                                        */
/* ========================================================================= */

static void emit_proc_rec(Emitter *em, Stmt *proc_st, bool is_root);

static void emit_nested_procs(Emitter *em, Stmt **body, int32_t nbody) {
    for (int32_t i = 0; i < nbody; i++) {
        Stmt *st = body[i];
        if (st->kind == ST_PROC) {
            emit_proc_rec(em, st, false);
        } else if (st->kind == ST_BEGIN || st->kind == ST_DO_SIMPLE ||
                   st->kind == ST_DO_WHILE || st->kind == ST_DO_ITER) {
            emit_nested_procs(em, st->body, st->nbody);
        } else if (st->kind == ST_IF) {
            if (st->then_stmt) emit_nested_procs(em, &st->then_stmt, 1);
            if (st->else_stmt) emit_nested_procs(em, &st->else_stmt, 1);
        }
    }
}

/* Pre-register all labels in this proc (excluding nested procs) so forward gotos & switches know every ID */
static void prescan_labels(Emitter *em, Stmt **body, int32_t nbody) {
    for (int32_t i = 0; i < nbody; i++) {
        Stmt *st = body[i];
        if (st->kind == ST_PROC) continue;
        if (st->kind != ST_ENTRY) {
            for (int32_t j = 0; j < st->nlabels; j++) {
                int32_t lid = 0;
                lookup_pir_label(em, st->labels[j].name, st->labels[j].has_sub,
                                 st->labels[j].sub_val, &lid);
                /* Sync label_id into Sym for label-const values */
                if (!st->labels[j].has_sub) {
                    Sym *ls = pl1_scope_lookup_local(em->cur_proc_scope, st->labels[j].name);
                    if (ls && ls->sc == SC_LABEL_CONST) ls->label_id = lid;
                }
            }
        }
        if (st->kind == ST_BEGIN || st->kind == ST_DO_SIMPLE ||
            st->kind == ST_DO_WHILE || st->kind == ST_DO_ITER) {
            prescan_labels(em, st->body, st->nbody);
        } else if (st->kind == ST_IF) {
            if (st->then_stmt) prescan_labels(em, &st->then_stmt, 1);
            if (st->else_stmt) prescan_labels(em, &st->else_stmt, 1);
        }
    }
}

static void emit_proc_rec(Emitter *em, Stmt *proc_st, bool is_root) {
    Scope *psc = proc_st->scope;
    /* Emit nested procedures first so their symbols are defined */
    emit_nested_procs(em, proc_st->body, proc_st->nbody);

    /* Reset per-proc emitter buffers */
    em->entry_buf.len = 0;
    em->body_buf.len = 0;
    if (em->entry_buf.data) em->entry_buf.data[0] = '\0';
    if (em->body_buf.data) em->body_buf.data[0] = '\0';
    em->next_reg = 0;
    em->next_lbl = 0;
    em->block_terminated = false;
    em->cur_proc_scope = psc;
    em->cur_scope = psc;
    em->locals = NULL;
    em->nlocals = 0;
    em->cap_locals = 0;
    em->nloops = 0;
    em->nlbl_map = 0;
    em->frame_reg = -1;
    em->catch_lbl = -1;
    em->dispatch_lbl = -1;
    em->dispatch_id_slot = -1;
    em->exn_temp_slot = -1;
    em->ret_ptr_slot = -1;
    em->ret_desc_slot = -1;
    em->cur_ret_ty = proc_st->has_returns ? proc_st->ret_ty : NULL;

    prescan_labels(em, proc_st->body, proc_st->nbody);

    bool has_entries = (psc->nentries > 0);
    bool need_frame = (psc->has_nested_procs || psc->has_nonlocal_targets || psc->frame_size > em->cc->ptr_bytes);
    if (need_frame) {
        int64_t fsz = psc->frame_size > em->cc->ptr_bytes ? psc->frame_size : em->cc->ptr_bytes * 2;
        em->frame_reg = hoist_alloca_bytes(em, fsz, 8);
        sb_printf(&em->entry_buf, "    store.ptr %%__env, %%v%d, align %d\n",
                  em->frame_reg, em->cc->ptr_bytes);
    }

    if (psc->has_nonlocal_targets) {
        em->catch_lbl = fresh_lbl(em);
        em->dispatch_lbl = fresh_lbl(em);
        em->dispatch_id_slot = hoist_alloca_scalar(em, "i32", 4);
        em->exn_temp_slot = hoist_alloca_scalar(em, "ptr", em->cc->ptr_bytes);
    }

    /* Return pointer/desc slots */
    em->ret_ptr_slot = hoist_alloca_scalar(em, "ptr", em->cc->ptr_bytes);
    em->ret_desc_slot = hoist_alloca_scalar(em, "i64", 8);

    /* Allocate local slots for SC_PARAM and non-frame SC_AUTO */
    for (int32_t i = 0; i < psc->nsyms; i++) {
        Sym *s = psc->syms[i];
        if (s->sc == SC_PARAM) {
            LocalSlot *ls = add_local_slot(em, s);
            if (!s->in_frame) {
                ls->ptr_reg = hoist_alloca_scalar(em, "ptr", em->cc->ptr_bytes);
                ls->desc_reg = hoist_alloca_scalar(em, "i64", 8);
            }
        } else if (s->sc == SC_AUTO) {
            LocalSlot *ls = add_local_slot(em, s);
            /* Check for dynamic automatic extents (e.g. `real_quick_info(n) bit(n)` in semantic_translator.pl1!) */
            bool is_dyn = false;
            if (s->ty->ndims > 0) {
                for (int32_t d = 0; d < s->ty->ndims; d++) {
                    int64_t cv = 0;
                    if (s->ty->dims[d].hi && !pl1_eval_const_int(psc, s->ty->dims[d].hi, &cv)) is_dyn = true;
                }
            }
            if (s->ty->len_expr && !s->ty->is_varying) {
                int64_t cv = 0;
                if (!pl1_eval_const_int(psc, s->ty->len_expr, &cv)) is_dyn = true;
            }
            if (is_dyn) {
                ls->dyn_ptr_reg = hoist_alloca_scalar(em, "ptr", em->cc->ptr_bytes);
            } else if (!s->in_frame) {
                int64_t sz = s->ty->size_bytes > 0 ? s->ty->size_bytes : 8;
                int64_t al = s->ty->align_bytes > 0 ? s->ty->align_bytes : 4;
                ls->ptr_reg = hoist_alloca_bytes(em, sz, al);
            }
        }
    }

    /* Initialize fixed auto variables BEFORE entry dispatch so secondary entries also see initialized autos! */
    for (int32_t i = 0; i < psc->nsyms; i++) {
        Sym *s = psc->syms[i];
        if (s->sc != SC_AUTO) continue;
        LocalSlot *ls = find_local_slot(em, s);
        if (ls && ls->dyn_ptr_reg >= 0) continue;
        LVal lv = emit_sym_lval(em, s);
        int64_t sz = s->ty->size_bytes > 0 ? s->ty->size_bytes : 8;
        int32_t z0 = emit_const_i32(em, 0);
        int32_t z8 = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = trunc.i8 %%v%d\n", z8, z0);
        int32_t szr = emit_const_i64(em, sz);
        sb_printf(&em->body_buf, "    memset %%v%d, %%v%d, %%v%d, align 1\n", lv.ptr_reg, z8, szr);
        if (s->has_init && s->ninit > 0) {
            if (s->ty->ndims == 0 && s->ty->kind != TY_STRUCT) {
                RVal iv = emit_expr(em, s->init_vals[0]);
                emit_store_lval(em, lv, iv);
            } else if (s->ty->ndims == 1) {
                int64_t lo = s->ty->dims[0].c_lo;
                for (int32_t k = 0; k < s->ninit; k++) {
                    Expr idx_e;
                    memset(&idx_e, 0, sizeof(idx_e));
                    idx_e.kind = EX_INT;
                    idx_e.ival = lo + k;
                    Expr *ap = &idx_e;
                    LVal elv = apply_subscripts_lval(em, lv, &ap, 1);
                    emit_store_lval(em, elv, emit_expr(em, s->init_vals[k]));
                }
            }
        }
    }

    /* Emit entry dispatch (if secondary entries exist) or direct entry binding */
    int32_t primary_start = fresh_lbl(em);
    if (has_entries) {
        sb_printf(&em->body_buf, "    switch.i32 %%__entry_idx, L%d\n", primary_start);
        for (int32_t i = 0; i < psc->nentries; i++) {
            char bname[64];
            snprintf(bname, sizeof(bname), "__entry_bind_%d", psc->entries[i]->entry_idx);
            int32_t bl = lookup_pir_label(em, arena_strdup(em->a, bname, strlen(bname)), false, 0, NULL);
            sb_printf(&em->body_buf, "        .case %d, L%d\n", psc->entries[i]->entry_idx, bl);
        }
        sb_printf(&em->body_buf, "    .endswitch\n");
        em->block_terminated = true;
    }

    emit_label(em, primary_start);
    emit_entry_binding(em, proc_st);

    /* Allocate dynamic autos (may depend on parameters, so after entry binding!) */
    for (int32_t i = 0; i < psc->nsyms; i++) {
        Sym *s = psc->syms[i];
        if (s->sc != SC_AUTO) continue;
        LocalSlot *ls = find_local_slot(em, s);
        if (ls && ls->dyn_ptr_reg >= 0) {
            /* Compute dynamic size in bytes & allocate via __pl1_alloc */
            int32_t elem_b = emit_const_i64(em, s->ty->size_bytes > 0 ? s->ty->size_bytes : 8);
            if (s->ty->kind == TY_BIT && s->ty->len_expr) {
                int32_t l = coerce_to_i64(em, emit_expr(em, s->ty->len_expr));
                int32_t t1 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 31\n", t1, l);
                int32_t t2 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = and.i64 %%v%d, -32\n", t2, t1);
                int32_t t3 = fresh_reg(em);
                sb_printf(&em->body_buf, "    %%v%d = div_s.i64 %%v%d, 8\n", t3, t2);
                elem_b = t3;
            } else if (s->ty->kind == TY_CHAR && s->ty->len_expr) {
                elem_b = coerce_to_i64(em, emit_expr(em, s->ty->len_expr));
            }
            int32_t tot = elem_b;
            for (int32_t d = 0; d < s->ty->ndims; d++) {
                if (s->ty->dims[d].hi) {
                    int32_t hi = coerce_to_i64(em, emit_expr(em, s->ty->dims[d].hi));
                    int32_t lo = s->ty->dims[d].lo ? coerce_to_i64(em, emit_expr(em, s->ty->dims[d].lo))
                                                   : emit_const_i64(em, 1);
                    int32_t diff = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = sub.i64 %%v%d, %%v%d\n", diff, hi, lo);
                    int32_t cnt = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = add.i64 %%v%d, 1\n", cnt, diff);
                    int32_t prod = fresh_reg(em);
                    sb_printf(&em->body_buf, "    %%v%d = mul.i64 %%v%d, %%v%d\n", prod, tot, cnt);
                    tot = prod;
                }
            }
            int32_t p = fresh_reg(em);
            sb_printf(&em->body_buf, "    %%v%d = call @__pl1_alloc (%%v%d)\n", p, tot);
            sb_printf(&em->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", p, ls->dyn_ptr_reg, em->cc->ptr_bytes);
        }
    }

    /* Emit procedure body statements */
    for (int32_t i = 0; i < proc_st->nbody; i++) {
        emit_stmt(em, proc_st->body[i]);
    }
    if (!em->block_terminated) {
        sb_printf(&em->body_buf, "    ret\n");
        em->block_terminated = true;
    }

    /* Emit non-local goto catch landing pad & label dispatch switch */
    if (psc->has_nonlocal_targets) {
        sb_printf(&em->body_buf, "L%d (%%exn: ptr):\n", em->catch_lbl);
        em->block_terminated = false;
        int32_t lid = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = call @__pl1_match_goto_exn (%%exn, %%v%d)\n",
                  lid, em->frame_reg);
        int32_t matched = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = cmp_ge_s.i32 %%v%d, 0\n", matched, lid);
        int32_t ltake = fresh_lbl(em), lrethrow = fresh_lbl(em);
        sb_printf(&em->body_buf, "    br %%v%d, L%d, L%d\n", matched, ltake, lrethrow);
        em->block_terminated = true;

        emit_label(em, ltake);
        sb_printf(&em->body_buf, "    store.i32 %%v%d, %%v%d, align 4\n", lid, em->dispatch_id_slot);
        sb_printf(&em->body_buf, "    jmp L%d\n", em->dispatch_lbl);
        em->block_terminated = true;

        emit_label(em, lrethrow);
        sb_printf(&em->body_buf, "    resume %%exn\n");
        em->block_terminated = true;

        emit_label(em, em->dispatch_lbl);
        int32_t tid = fresh_reg(em);
        sb_printf(&em->body_buf, "    %%v%d = load.i32 %%v%d, align 4\n", tid, em->dispatch_id_slot);
        int32_t ltrap = fresh_lbl(em);
        sb_printf(&em->body_buf, "    switch.i32 %%v%d, L%d\n", tid, ltrap);
        for (int32_t i = 0; i < em->nlbl_map; i++) {
            if (!em->lbl_map[i].has_sub && strncmp(em->lbl_map[i].name, "__entry_", 8) != 0) {
                sb_printf(&em->body_buf, "        .case %d, L%d\n",
                          em->lbl_map[i].label_id, em->lbl_map[i].pir_lbl);
            }
        }
        sb_printf(&em->body_buf, "    .endswitch\n");
        em->block_terminated = true;
        emit_label(em, ltrap);
        sb_printf(&em->body_buf, "    trap\n");
        em->block_terminated = true;
    }

    /* Assemble final .proc definition(s) */
    if (has_entries) {
        char body_nm[256];
        snprintf(body_nm, sizeof(body_nm), "%s__body", psc->proc_name);
        declset_add(em->a, &em->defined_procs, arena_strdup(em->a, body_nm, strlen(body_nm)));
        sb_printf(&em->procs,
                  ".proc @%s (%%__entry_idx: i32, %%__env: ptr, %%__args: ptr, %%__descs: ptr, %%__nargs: i32) : void, cc \"internal\"\n"
                  "entry:\n", body_nm);
        if (em->entry_buf.len > 0) sb_append(&em->procs, em->entry_buf.data, em->entry_buf.len);
        sb_printf(&em->procs, "    jmp L0_start\nL0_start:\n");
        if (em->body_buf.len > 0) sb_append(&em->procs, em->body_buf.data, em->body_buf.len);
        sb_printf(&em->procs, ".endproc\n\n");

        /* Emit primary entry wrapper(s) for all labels on ST_PROC */
        for (int32_t i = 0; i < proc_st->nlabels; i++) {
            const char *m = is_root ? pl1_mangle_entry(em->a, proc_st->labels[i].name) : psc->proc_name;
            if (!declset_add(em->a, &em->defined_procs, m)) continue;
            sb_printf(&em->procs,
                      ".proc %s@%s (%%__env: ptr, %%__args: ptr, %%__descs: ptr, %%__nargs: i32) : void, cc \"internal\"\n"
                      "entry:\n"
                      "    %%z = const.i32 0\n"
                      "    call @%s (%%z, %%__env, %%__args, %%__descs, %%__nargs)\n"
                      "    ret\n"
                      ".endproc\n\n",
                      is_root ? "export " : "", m, body_nm);
        }
        /* Emit secondary entry wrapper(s) for each ST_ENTRY */
        const char *root_lbl = (is_root && proc_st->nlabels > 0) ? proc_st->labels[0].name : NULL;
        char seg_base[128];
        seg_base[0] = '\0';
        if (root_lbl) {
            const char *dl = strchr(root_lbl, '$');
            size_t bl = dl ? (size_t)(dl - root_lbl) : strlen(root_lbl);
            if (bl >= sizeof(seg_base)) bl = sizeof(seg_base) - 1;
            memcpy(seg_base, root_lbl, bl);
            seg_base[bl] = '\0';
        }
        for (int32_t e = 0; e < psc->nentries; e++) {
            Stmt *es = psc->entries[e];
            for (int32_t j = 0; j < es->nlabels; j++) {
                const char *enm = es->labels[j].name;
                const char *m;
                if (is_root) {
                    if (seg_base[0] && !strchr(enm, '$')) {
                        char qnm[256];
                        snprintf(qnm, sizeof(qnm), "%s$%s", seg_base, enm);
                        m = pl1_mangle_entry(em->a, qnm);
                    } else {
                        m = pl1_mangle_entry(em->a, enm);
                    }
                } else {
                    char qnm[256];
                    snprintf(qnm, sizeof(qnm), "%s__e_%s", psc->proc_name, enm);
                    for (char *cp = qnm; *cp; cp++) if (*cp == '$') *cp = '_';
                    m = arena_strdup(em->a, qnm, strlen(qnm));
                }
                if (!declset_add(em->a, &em->defined_procs, m)) continue;
                sb_printf(&em->procs,
                          ".proc %s@%s (%%__env: ptr, %%__args: ptr, %%__descs: ptr, %%__nargs: i32) : void, cc \"internal\"\n"
                          "entry:\n"
                          "    %%eid = const.i32 %d\n"
                          "    call @%s (%%eid, %%__env, %%__args, %%__descs, %%__nargs)\n"
                          "    ret\n"
                          ".endproc\n\n",
                          is_root ? "export " : "", m, es->entry_idx, body_nm);
            }
        }
    } else {
        declset_add(em->a, &em->defined_procs, psc->proc_name);
        sb_printf(&em->procs,
                  ".proc %s@%s (%%__env: ptr, %%__args: ptr, %%__descs: ptr, %%__nargs: i32) : void, cc \"internal\"\n"
                  "entry:\n",
                  is_root ? "export " : "", psc->proc_name);
        if (em->entry_buf.len > 0) sb_append(&em->procs, em->entry_buf.data, em->entry_buf.len);
        sb_printf(&em->procs, "    jmp L0_start\nL0_start:\n");
        if (em->body_buf.len > 0) sb_append(&em->procs, em->body_buf.data, em->body_buf.len);
        sb_printf(&em->procs, ".endproc\n\n");

        /* Additional alias labels on root proc (e.g. `pl1exl: v2pl1: pl1: proc`) */
        for (int32_t i = 1; i < proc_st->nlabels; i++) {
            const char *m = pl1_mangle_entry(em->a, proc_st->labels[i].name);
            if (!declset_add(em->a, &em->defined_procs, m)) continue;
            sb_printf(&em->procs,
                      ".proc export @%s (%%__env: ptr, %%__args: ptr, %%__descs: ptr, %%__nargs: i32) : void, cc \"internal\"\n"
                      "entry:\n"
                      "    call @%s (%%__env, %%__args, %%__descs, %%__nargs)\n"
                      "    ret\n"
                      ".endproc\n\n",
                      m, psc->proc_name);
        }
    }

    /* If options(main), emit C `@main` wrapper */
    if (is_root && proc_st->is_options_main) {
        sb_printf(&em->procs,
                  ".proc export @main (%%argc: i32 signext, %%argv: ptr) : i32, cc \"c\", signext\n"
                  "entry:\n"
                  "    call @__pl1_rt_init_args (%%argc, %%argv)\n"
                  "    %%z_env = const.ptr null\n"
                  "    %%z_args = const.ptr null\n"
                  "    %%z_descs = const.ptr null\n"
                  "    %%z_n = const.i32 0\n"
                  "    call @%s (%%z_env, %%z_args, %%z_descs, %%z_n)\n"
                  "    call @__pl1_rt_fini ()\n"
                  "    %%rc = const.i32 0\n"
                  "    ret %%rc\n"
                  ".endproc\n\n",
                  psc->proc_name);
    }
}

/* Pre-collect all locally defined procedure names so we never emit duplicate `.proc extern` */
static void prescan_defined_procs(Emitter *em, Stmt *proc_st, bool is_root) {
    Scope *psc = proc_st->scope;
    if (is_root) {
        const char *root_lbl = proc_st->nlabels > 0 ? proc_st->labels[0].name : NULL;
        char seg_base[128];
        seg_base[0] = '\0';
        if (root_lbl) {
            const char *dl = strchr(root_lbl, '$');
            size_t bl = dl ? (size_t)(dl - root_lbl) : strlen(root_lbl);
            if (bl >= sizeof(seg_base)) bl = sizeof(seg_base) - 1;
            memcpy(seg_base, root_lbl, bl);
            seg_base[bl] = '\0';
        }
        for (int32_t i = 0; i < proc_st->nlabels; i++) {
            declset_add(em->a, &em->defined_procs, pl1_mangle_entry(em->a, proc_st->labels[i].name));
        }
        for (int32_t e = 0; e < psc->nentries; e++) {
            for (int32_t j = 0; j < psc->entries[e]->nlabels; j++) {
                const char *enm = psc->entries[e]->labels[j].name;
                if (seg_base[0] && !strchr(enm, '$')) {
                    char qnm[256];
                    snprintf(qnm, sizeof(qnm), "%s$%s", seg_base, enm);
                    declset_add(em->a, &em->defined_procs, pl1_mangle_entry(em->a, qnm));
                } else {
                    declset_add(em->a, &em->defined_procs, pl1_mangle_entry(em->a, enm));
                }
            }
        }
    } else {
        declset_add(em->a, &em->defined_procs, psc->proc_name);
        for (int32_t e = 0; e < psc->nentries; e++) {
            for (int32_t j = 0; j < psc->entries[e]->nlabels; j++) {
                char qnm[256];
                snprintf(qnm, sizeof(qnm), "%s__e_%s", psc->proc_name, psc->entries[e]->labels[j].name);
                for (char *cp = qnm; *cp; cp++) if (*cp == '$') *cp = '_';
                declset_add(em->a, &em->defined_procs, arena_strdup(em->a, qnm, strlen(qnm)));
            }
        }
    }
    for (int32_t i = 0; i < psc->nchildren; i++) {
        if (psc->children[i]->owner && psc->children[i]->owner->kind == ST_PROC) {
            prescan_defined_procs(em, psc->children[i]->owner, false);
        }
    }
}

bool pl1_emit_pir(Pl1Compiler *cc, Stmt *root, FILE *out) {
    Emitter em;
    memset(&em, 0, sizeof(em));
    em.cc = cc;
    em.a = &cc->arena;
    sb_init(&em.header);
    sb_init(&em.procs);
    sb_init(&em.entry_buf);
    sb_init(&em.body_buf);

    sb_printf(&em.header, "; Generated by pl1boot -> PIR v1.0.0 HIR\n");
    sb_printf(&em.header, ".target \"%s\"\n\n", cc->target);
    emit_runtime_externs(&em);

    /* Pre-register defined procs (and clear defined_procs before emitting wrappers? No: keep a separate
       check or simply pass defined_procs into declare_extern_pl1_proc! Wait: we used defined_procs
       in emit_proc_rec to deduplicate wrappers, so let's reset defined_procs after prescan or use
       extern_procs pre-seeded with defined names!) */
    prescan_defined_procs(&em, root, true);
    /* Move pre-scanned defined names into extern_procs so declare_extern_pl1_proc skips them! */
    for (int32_t i = 0; i < em.defined_procs.len; i++) {
        declset_add(em.a, &em.extern_procs, em.defined_procs.names[i]);
    }
    em.defined_procs.len = 0;

    /* If --define-globals is set, define all root-scope `external static` symbols as `.data export` */
    if (cc->define_globals && root->scope) {
        Scope *rsc = root->scope;
        for (int32_t i = 0; i < rsc->nsyms; i++) {
            Sym *s = rsc->syms[i];
            if (s->sc == SC_STATIC_EXT && s->mangled && declset_add(em.a, &em.defined_globals, s->mangled)) {
                int64_t sz = s->ty->size_bytes > 0 ? s->ty->size_bytes : 8;
                int64_t al = s->ty->align_bytes > 0 ? s->ty->align_bytes : 8;
                if (al < 4) al = 4;
                uint8_t *buf = (uint8_t *)calloc(1, (size_t)sz);
                if (!buf) exit(1);
                fill_static_sym(rsc, s, buf, sz, 0);
                bool all_zero = true;
                for (int64_t k = 0; k < sz; k++) {
                    if (buf[k] != 0) { all_zero = false; break; }
                }
                sb_printf(&em.header, ".data export @%s, align %lld\n", s->mangled, (long long)al);
                if (all_zero) {
                    sb_printf(&em.header, "    .zero %lld\n", (long long)sz);
                } else {
                    for (int64_t off = 0; off < sz; off += 16) {
                        sb_printf(&em.header, "    .i8 ");
                        int64_t end = off + 16 < sz ? off + 16 : sz;
                        for (int64_t k = off; k < end; k++) {
                            if (k > off) sb_printf(&em.header, ", ");
                            sb_printf(&em.header, "%u", (unsigned)buf[k]);
                        }
                        sb_printf(&em.header, "\n");
                    }
                }
                sb_printf(&em.header, ".enddata\n");
                free(buf);
            }
        }
    }

    emit_proc_rec(&em, root, true);

    if (em.header.len > 0) fwrite(em.header.data, 1, em.header.len, out);
    fputc('\n', out);
    if (em.procs.len > 0) fwrite(em.procs.data, 1, em.procs.len, out);

    sb_free(&em.header);
    sb_free(&em.procs);
    sb_free(&em.entry_buf);
    sb_free(&em.body_buf);
    return cc->error_count == 0;
}
