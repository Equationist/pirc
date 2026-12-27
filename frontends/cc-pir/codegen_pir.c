/*
 * PIR v1.0.0 HIR Code Generator for cc-pir.
 *
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Adapted from slimcc:
 *   Copyright (c) 2019 Rui Ueyama
 *   Copyright (c) 2023-2026 Hsiang-Ying Fu
 *   MIT License (see LICENSE).
 */
#include "slimcc.h"

#include <ctype.h>
#include <math.h>
#ifdef _WIN32
#include <direct.h>
#endif

/* =========================================================================
 * 1. Dynamic String Buffer & Module-Level Registries
 * ========================================================================= */

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
} SBuf;

static void sb_init(SBuf *sb) {
  sb->buf = NULL;
  sb->len = 0;
  sb->cap = 0;
}

static void sb_reserve(SBuf *sb, size_t extra) {
  if (sb->len + extra + 1 <= sb->cap)
    return;
  size_t ncap = sb->cap ? sb->cap * 2 : 1024;
  while (ncap < sb->len + extra + 1)
    ncap *= 2;
  sb->buf = realloc(sb->buf, ncap);
  if (!sb->buf)
    abort();
  sb->cap = ncap;
}

static void sb_append(SBuf *sb, const char *s, size_t n) {
  sb_reserve(sb, n);
  memcpy(sb->buf + sb->len, s, n);
  sb->len += n;
  sb->buf[sb->len] = '\0';
}

static void sb_printf(SBuf *sb, const char *fmt, ...) FMTCHK(2, 3);
static void sb_printf(SBuf *sb, const char *fmt, ...) {
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (n < 0) {
    va_end(ap2);
    abort();
  }
  sb_reserve(sb, (size_t)n);
  vsnprintf(sb->buf + sb->len, (size_t)n + 1, fmt, ap2);
  va_end(ap2);
  sb->len += (size_t)n;
}

static void sb_free(SBuf *sb) {
  free(sb->buf);
  sb->buf = NULL;
  sb->len = 0;
  sb->cap = 0;
}

typedef struct {
  const char *sym_name;
  char *buf;
  size_t len;
} StaticLvarOut;

/* Backend per-function output stored on Obj::output */
struct FuncObj {
  char *buf;
  size_t buflen;
  char *internal_hdr;
  size_t internal_hdr_len;
  size_t c_hdr_len;
  char *dbg_buf;
  size_t dbg_len;
  StaticLvarOut *static_lvars;
  int static_lvar_cnt;
  Obj **refs;
  int ref_cnt;
  int ref_cap;
  uint32_t tbaa_used_buckets;
};

/* Functions that must keep cc "c" (address-taken, indirect/sig-override call,
 * alias target, non-static symbol collision, etc.). Keyed by PIR symbol name. */
static HashMap pir_func_requires_c_cc;

static void emit_global_def(SBuf *sb, Obj *var);

/* Registered PIR structural type declarations (`.type @T_N, ...`) */
typedef struct {
  char *name;
  char *def_str;
} PirTypeEntry;

static PirTypeEntry *pir_types;
static int pir_type_cnt;
static int pir_type_cap;
static HashMap pir_type_by_def;

/* Registered PIR indirect/override call signatures (`.sig @S_N ...`) */
typedef struct {
  char *name;
  char *def_str;
} PirSigEntry;

static PirSigEntry *pir_sigs;
static int pir_sig_cnt;
static int pir_sig_cap;
static HashMap pir_sig_by_def;

/* Debug file table & structured PIR debug info registries */
static bool *debug_file_used;
static int *debug_file_id;
static int debug_file_cap;
static StringArray debug_files;
static SBuf dbg_types_sb;
static SBuf dbg_globals_sb;
static HashMap dbg_type_by_key;
static HashMap dbg_record_by_ptr;
static int dbg_next_type_id;
static int dbg_next_sp_id;
static int dbg_next_gv_id;
static int dbg_next_var_id;

static bool need_atomic_lock_helpers;
static bool need_mulsc3;
static bool need_divsc3;
static bool need_muldc3;
static bool need_divdc3;

/* =========================================================================
 * 2. Alignment & Interface Helpers
 * ========================================================================= */

static void *pir_xrealloc(void *p, size_t sz) {
  void *res = realloc(p, sz);
  if (!res && sz > 0)
    error("out of memory");
  return res;
}

static int32_t align_floor_pow2(int32_t al) {
  if (al <= 1)
    return 1;
  int32_t p2 = 1;
  while (p2 < (1 << 28) && p2 * 2 <= al)
    p2 *= 2;
  return p2;
}

static int32_t align_ceil_pow2(int32_t al, int32_t max_al) {
  if (al <= 1)
    return 1;
  if (max_al <= 0 || max_al > (1 << 28))
    max_al = (1 << 28);
  int32_t p2 = 1;
  while (p2 < al && p2 < max_al)
    p2 <<= 1;
  return p2;
}

static void ensure_debug_file_cap(int need) {
  if (need < debug_file_cap)
    return;
  int old_cap = debug_file_cap;
  int new_cap = old_cap ? old_cap * 2 : 16;
  while (new_cap <= need)
    new_cap *= 2;
  debug_file_used = pir_xrealloc(debug_file_used, (size_t)new_cap * sizeof(bool));
  debug_file_id = pir_xrealloc(debug_file_id, (size_t)new_cap * sizeof(int));
  memset(debug_file_used + old_cap, 0, (size_t)(new_cap - old_cap) * sizeof(bool));
  debug_file_cap = new_cap;
}

int64_t align_to(int64_t n, int64_t align) {
  if (align <= 1)
    return n;
  return (n + align - 1) / align * align;
}

bool bitint_rtn_need_copy(size_t width) {
  return width > 64;
}

/* =========================================================================
 * 3. Symbol Name Mangling & Escaping
 * ========================================================================= */

static bool is_bare_pir_ident(const char *s) {
  if (!s || !s[0])
    return false;
  if (!(isalpha((unsigned char)s[0]) || s[0] == '_'))
    return false;
  for (const char *p = s + 1; *p; p++) {
    if (!(isalnum((unsigned char)*p) || *p == '_'))
      return false;
  }
  return true;
}

static const char *get_raw_c_sym(Obj *var, bool *out_is_raw) {
  if (out_is_raw)
    *out_is_raw = false;
  const char *raw = var->asm_name ? var->asm_name : var->name;
  if (!raw || !raw[0])
    return "";
  if (var->asm_name) {
    if (raw[0] == '\x01')
      raw++;
    /* On Mach-O (e.g. aarch64-apple-darwin / arm64-apple-macos), pirc prepends '_'
     * automatically; macOS SDK __DARWIN_ALIAS macros emit __asm("_sym"). Strip 1 leading '_'.
     * If an explicit __asm__("sym") has no leading '_' on a '_' prefix target, emit @raw"sym"
     * so Mach-O does not prepend '_'. */
    bool has_us_prefix = pir_tinfo.loaded
        ? (pir_tinfo.sym_prefix[0] == '_')
        : (opt_pir_target && (strstr(opt_pir_target, "darwin") || strstr(opt_pir_target, "macos")));
    if (has_us_prefix) {
      if (raw[0] == '_')
        raw++;
      else if (raw[0] != '\0' && out_is_raw)
        *out_is_raw = true;
    }
  }
  return raw;
}

static const char *pir_sym_name(Obj *var) {
  bool is_raw = false;
  const char *raw = get_raw_c_sym(var, &is_raw);
  if (!is_raw && is_bare_pir_ident(raw)) {
    return raw;
  }

  /* Check if we already assigned a clean name for this exact Obj* via var->ptr
   * (var->ptr is unused on globals/functions/static_lvars in PIR mode!). */
  if (var->kind != OBJ_LOCAL && var->kind != OBJ_INDIR && var->ptr)
    return var->ptr;

  SBuf sb;
  sb_init(&sb);
  if (is_raw) {
    sb_printf(&sb, "\x01%s", raw);
  } else if (raw[0] == '.' && !var->asm_name) {
    /* Internal compiler label like .L..0 or .L.data.3 -> __pir_L_... */
    sb_printf(&sb, "__pir_");
    for (const char *p = raw; *p; p++) {
      if (isalnum((unsigned char)*p) || *p == '_')
        sb_printf(&sb, "%c", *p);
      else
        sb_printf(&sb, "_");
    }
  } else {
    /* External/user symbol with special chars: keep raw, quoted at emit. */
    sb_printf(&sb, "%s", raw[0] ? raw : "__pir_anon");
  }
  char *res = arena_strdup(&cc1_arena, sb.buf ? sb.buf : "__pir_anon");
  sb_free(&sb);
  if (var->kind != OBJ_LOCAL && var->kind != OBJ_INDIR)
    var->ptr = res;
  return res;
}

static void mark_func_requires_c_cc(Obj *var) {
  if (!var)
    return;
  const char *sname = pir_sym_name(var);
  hashmap_put(&pir_func_requires_c_cc, sname, (void *)1);
}

static bool func_requires_c_cc(Obj *var) {
  if (!var)
    return true;
  return hashmap_get(&pir_func_requires_c_cc, pir_sym_name(var)) != NULL;
}

static void sb_emit_sym(SBuf *sb, const char *name) {
  bool is_raw = (name && name[0] == '\x01');
  if (is_raw)
    name++;
  if (!is_raw && is_bare_pir_ident(name)) {
    sb_printf(sb, "@%s", name);
  } else {
    sb_printf(sb, is_raw ? "@raw\"" : "@\"");
    for (const char *p = name; *p; p++) {
      unsigned char c = (unsigned char)*p;
      if (c == '"' || c == '\\')
        sb_printf(sb, "\\%c", (char)c);
      else if (c == '\n')
        sb_printf(sb, "\\n");
      else if (c == '\r')
        sb_printf(sb, "\\r");
      else if (c == '\t')
        sb_printf(sb, "\\t");
      else if (c < 32 || c >= 127)
        sb_printf(sb, "\\x%02x", c);
      else
        sb_printf(sb, "%c", (char)c);
    }
    sb_printf(sb, "\"");
  }
}

static void sb_emit_escaped_bytes(SBuf *sb, const char *s, size_t len, bool escape_nul) {
  sb_printf(sb, "\"");
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '\\')
      sb_printf(sb, "\\\\");
    else if (c == '"')
      sb_printf(sb, "\\\"");
    else if (c == '\n')
      sb_printf(sb, "\\n");
    else if (c == '\r')
      sb_printf(sb, "\\r");
    else if (c == '\t')
      sb_printf(sb, "\\t");
    else if (escape_nul && c == 0)
      sb_printf(sb, "\\0");
    else if (c >= 32 && c < 127)
      sb_printf(sb, "%c", (char)c);
    else
      sb_printf(sb, "\\x%02x", c);
  }
  sb_printf(sb, "\"");
}

static void sb_emit_escaped_str(SBuf *sb, const char *s) {
  sb_emit_escaped_bytes(sb, s, strlen(s), false);
}

/* =========================================================================
 * 4. Type Classification & PIR Structural Type / Signature Registration
 * ========================================================================= */

static bool is_agg_ty(Type *ty) {
  return ty->kind == TY_STRUCT || ty->kind == TY_UNION;
}

static bool is_bitint_mem(Type *ty) {
  return ty->kind == TY_BITINT && ty->bit_cnt > 64;
}

static bool is_mem_val_ty(Type *ty) {
  return is_agg_ty(ty) || is_bitint_mem(ty) || is_complex(ty);
}

static int64_t agg_copy_size(Type *ty) {
  if (ty && ty->is_flexible && ty->origin && ty->origin->size > 0)
    return ty->origin->size;
  return ty ? ty->size : 0;
}

static const char *pir_scalar_ty_name(Type *ty) {
  switch (ty->kind) {
  case TY_VOID:     return "void";
  case TY_BOOL:
  case TY_CHAR:
  case TY_PCHAR:    return "i8";
  case TY_SHORT:    return "i16";
  case TY_INT:      return (ty->size == 2) ? "i16" : "i32";
  case TY_LONG:     return (ty->size == 4) ? "i32" : "i64";
  case TY_LONGLONG: return "i64";
  case TY_INT128:   return "i128";
  case TY_FLOAT:    return "f32";
  case TY_DOUBLE:
  case TY_LDOUBLE:  return "f64";
  case TY_PTR:
  case TY_NULLPTR:
  case TY_ARRAY:
  case TY_VLA:
  case TY_FUNC:     return "ptr";
  case TY_BITINT:
    if (ty->bit_cnt <= 8) return "i8";
    if (ty->bit_cnt <= 16) return "i16";
    if (ty->bit_cnt <= 32) return "i32";
    if (ty->bit_cnt <= 64) return "i64";
    return "ptr";
  case TY_STRUCT:
  case TY_UNION:
  case TY_CFLOAT:
  case TY_CDOUBLE:
  case TY_CLDOUBLE:
    return "ptr";
  default:
    return "i64";
  }
}

static bool is_darwin_a64_bitint_i32_abi(Type *ty) {
  if (!ty || ty->kind != TY_BITINT)
    return false;
  if (pir_tinfo.loaded) {
    if (strcmp(pir_tinfo.arch, "aarch64") != 0 || strcmp(pir_tinfo.os, "macos") != 0)
      return false;
  } else {
    if (is_x64_pir_target())
      return false;
    if (!opt_pir_target || (!strstr(opt_pir_target, "darwin") && !strstr(opt_pir_target, "macos")))
      return false;
  }
  return ty->bit_cnt < 32 && ty->bit_cnt != 1 && ty->bit_cnt != 8 && ty->bit_cnt != 16;
}

static const char *pir_abi_scalar_ty_name(Type *ty) {
  if (is_darwin_a64_bitint_i32_abi(ty))
    return "i32";
  return pir_scalar_ty_name(ty);
}

static const char *pir_ret_ty_name(Type *rty) {
  if (!rty || rty->kind == TY_VOID || (is_agg_ty(rty) && rty->size <= 0))
    return "void";
  return pir_abi_scalar_ty_name(rty);
}

static Type *abi_ret_type(Type *rty);

static bool is_internal_cc_scalar_ty(Type *ty) {
  if (!ty || is_mem_val_ty(ty) || is_agg_ty(ty) || (ty->qual & Q_ATOMIC))
    return false;
  switch (ty->kind) {
  case TY_BOOL:
  case TY_PCHAR:
  case TY_CHAR:
  case TY_SHORT:
  case TY_INT:
  case TY_LONG:
  case TY_LONGLONG:
  case TY_FLOAT:
  case TY_DOUBLE:
  case TY_LDOUBLE:
  case TY_PTR:
  case TY_NULLPTR:
    return true;
  default:
    return false;
  }
}

static bool func_eligible_for_internal_cc(Obj *fn) {
  if (!fn || !fn->is_definition || fn->is_weak || fn->asm_name || fn->alias_name ||
      fn->section_name || fn->is_constructor || fn->is_destructor ||
      fn->is_used || fn->returns_twice)
    return false;
  if (!fn->name || strcmp(fn->name, "main") == 0)
    return false;
  if (!fn->ty || fn->ty->kind != TY_FUNC ||
      fn->ty->is_variadic || fn->ty->is_oldstyle || fn->ty->is_oldstyle_def)
    return false;
  Type *rty = abi_ret_type(fn->ty->return_ty);
  if (!rty)
    return false;
  if (rty->kind != TY_VOID && !is_internal_cc_scalar_ty(rty))
    return false;
  for (Obj *p = fn->ty->param_list; p; p = p->param_next) {
    if (!is_internal_cc_scalar_ty(p->ty))
      return false;
  }
  return true;
}

static int pir_scalar_align(Type *ty) {
  if (ty->align > 0 && (ty->align & (ty->align - 1)) == 0)
    return ty->align;
  switch (ty->kind) {
  case TY_BOOL:
  case TY_CHAR:
  case TY_PCHAR:    return 1;
  case TY_SHORT:    return ty_short->align;
  case TY_INT:      return ty_int->align;
  case TY_FLOAT:    return ty_float->align;
  case TY_LONG:     return ty_long->align;
  case TY_PTR:
  case TY_NULLPTR:  return pir_ptr_align();
  default:          return is_ip16_pir_target() ? pir_ptr_align() : 8;
  }
}

static int32_t c_agg_member_natural_align_rec(Type *ty, int depth) {
  if (!ty || depth > 256)
    return 1;
  if (ty->kind == TY_ARRAY)
    return c_agg_member_natural_align_rec(ty->base, depth + 1);
  if (ty->kind != TY_STRUCT && ty->kind != TY_UNION)
    return ty->align > 0 ? ty->align : 1;
  int32_t max_al = 1;
  for (Member *m = ty->members; m; m = m->next) {
    if (m->is_bitfield && !m->name)
      continue;
    int32_t ma = m->is_packed ? 1 : (m->ty->align > 0 ? m->ty->align : 1);
    if (m->alt_align > ma)
      ma = m->alt_align;
    if (ma > max_al)
      max_al = ma;
  }
  return max_al;
}

static const char *register_pir_type_def(const char *def_str) {
  const char *existing = hashmap_get(&pir_type_by_def, def_str);
  if (existing)
    return existing;

  if (pir_type_cnt == pir_type_cap) {
    pir_type_cap = pir_type_cap ? pir_type_cap * 2 : 32;
    pir_types = pir_xrealloc(pir_types, (size_t)pir_type_cap * sizeof(PirTypeEntry));
  }
  int id = pir_type_cnt++;
  char *name = arena_format(&cc1_arena, "T_%d", id);
  char *def = arena_strdup(&cc1_arena, def_str);
  pir_types[id].name = name;
  pir_types[id].def_str = def;
  hashmap_put(&pir_type_by_def, def, name);
  return name;
}

static Type *abi_ret_type(Type *rty) {
  return (rty && (rty->qual & Q_ATOMIC)) ? rty : unqual(rty);
}

static int32_t abi_agg_align(Type *ty) {
  Type *u = unqual(ty);
  int32_t al = (u->align > 0) ? u->align : 1;
  if ((ty->qual & Q_ATOMIC) &&
      (ty->size == 2 || ty->size == 4 || ty->size == 8 || ty->size == 16) &&
      al < (int32_t)ty->size)
    al = (int32_t)ty->size;
  return al;
}

static const char *emit_opaque_agg_def(int64_t sz, int32_t elem_al, int32_t al, bool force_mem) {
  SBuf sb;
  sb_init(&sb);
  int32_t nat_al = 1;
  if (elem_al >= 16 && (sz % 16) == 0)      { sb_printf(&sb, "array, %" PRIi64 ", i128", sz / 16); nat_al = ty_int128->align; }
  else if (elem_al >= 8 && (sz % 8) == 0)   { sb_printf(&sb, "array, %" PRIi64 ", i64", sz / 8);   nat_al = ty_llong->align; }
  else if (elem_al >= 4 && (sz % 4) == 0)   { sb_printf(&sb, "array, %" PRIi64 ", i32", sz / 4);   nat_al = ty_float->align; }
  else if (elem_al >= 2 && (sz % 2) == 0)   { sb_printf(&sb, "array, %" PRIi64 ", i16", sz / 2);   nat_al = ty_short->align; }
  else                                      { sb_printf(&sb, "array, %" PRIi64 ", i8", sz);        nat_al = 1; }
  if (al > nat_al)
    sb_printf(&sb, ", align %d", align_ceil_pow2(al, 4096));
  if (force_mem)
    sb_printf(&sb, ", memory");
  const char *res = register_pir_type_def(sb.buf);
  sb_free(&sb);
  return res;
}

static const char *get_pir_agg_type_name_rec(Type *ty, int32_t max_al, int depth);

static void emit_pir_field_type_ref(SBuf *sb, Type *ty, int32_t max_al, int depth) {
  if ((ty->qual & Q_ATOMIC) || is_agg_ty(ty) || is_complex(ty) || is_bitint_mem(ty)) {
    sb_printf(sb, "@%s", get_pir_agg_type_name_rec(ty, max_al, depth + 1));
    return;
  }
  if (ty->kind == TY_ARRAY) {
    sb_printf(sb, "array(%" PRIi64 ", ", ty->array_len > 0 ? ty->array_len : 1);
    emit_pir_field_type_ref(sb, ty->base, max_al, depth + 1);
    sb_printf(sb, ")");
    return;
  }
  const char *st = pir_scalar_ty_name(ty);
  int32_t sal = pir_scalar_align(ty);
  if (max_al > 0 && sal > max_al) {
    SBuf wb;
    sb_init(&wb);
    sb_printf(&wb, "layout, size %" PRIi64 ", align %d\n    .at 0, %s\n.endtype",
              ty->size > 0 ? ty->size : (int64_t)sal, align_ceil_pow2(max_al, 4096), st);
    sb_printf(sb, "@%s", register_pir_type_def(wb.buf));
    sb_free(&wb);
    return;
  }
  sb_printf(sb, "%s", st);
}

static void flush_bf_span(SBuf *fields, int64_t *bf_s, int64_t *bf_e) {
  if (*bf_s < 0)
    return;
  int64_t len = *bf_e - *bf_s + 1;
  if (len == 1)
    sb_printf(fields, "    .at %" PRIi64 ", i8\n", *bf_s);
  else
    sb_printf(fields, "    .at %" PRIi64 ", array(%" PRIi64 ", i8)\n", *bf_s, len);
  *bf_s = *bf_e = -1;
}

static bool is_sysv_x64_pir_target(void) {
  if (!is_x64_pir_target())
    return false;
  if (pir_tinfo.loaded)
    return strcmp(pir_tinfo.os, "windows") != 0;
  return !opt_pir_target ||
         (!strstr(opt_pir_target, "windows") && !strstr(opt_pir_target, "mingw"));
}

/* Build a PIR structural type `@T_N` reflecting C's `Type *ty` layout, size,
 * natural vs explicit alignment, and memory-class modifiers so `pirc`'s C-ABI
 * lowering classifies it accurately for every target architecture. */
static const char *get_pir_agg_type_name_rec(Type *ty, int32_t max_al, int depth) {
  int64_t csz = agg_copy_size(ty);
  int64_t sz = csz > 0 ? csz : 1;
  int32_t al = abi_agg_align(ty);
  if (max_al > 0 && al > max_al)
    al = max_al;
  int32_t nat_al = c_agg_member_natural_align_rec(ty, 0);
  int32_t elem_al = (al < nat_al) ? al : nat_al;
  bool is_sysv_x64 = is_sysv_x64_pir_target();

  if (depth > 256 || (ty->qual & Q_ATOMIC) || ty->is_flexible)
    return emit_opaque_agg_def(sz, (ty->qual & Q_ATOMIC) ? 1 : elem_al, al, is_sysv_x64);

  if (is_complex(ty)) {
    const char *et = (ty->kind == TY_CFLOAT) ? "f32" : "f64";
    int32_t eal = (ty->kind == TY_CFLOAT) ? 4 : 8;
    SBuf sb;
    sb_init(&sb);
    sb_printf(&sb, "%s", al < eal ? "packed" : "struct");
    if (al > (al < eal ? 1 : eal))
      sb_printf(&sb, ", align %d", align_ceil_pow2(al, 4096));
    sb_printf(&sb, "\n    .field %s\n    .field %s\n.endtype", et, et);
    const char *res = register_pir_type_def(sb.buf);
    sb_free(&sb);
    return res;
  }

  if (ty->kind != TY_STRUCT && ty->kind != TY_UNION)
    return emit_opaque_agg_def(sz, elem_al, al, false);

  if (csz <= 0)
    return register_pir_type_def("layout, size 1, align 1\n.endtype");

  int32_t lay_al = align_ceil_pow2(elem_al > 0 ? elem_al : 1, 4096);
  int32_t out_al = align_ceil_pow2(al > 0 ? al : 1, 4096);

  if (ty->kind == TY_STRUCT) {
    bool has_active = false;
    int mcnt = 0;
    for (Member *m = ty->members; m; m = m->next) {
      if ((m->is_bitfield && (!m->name || m->bit_width <= 0)) || (!m->is_bitfield && m->ty->size <= 0))
        continue;
      has_active = true;
      mcnt++;
    }
    if (!has_active) {
      SBuf sb;
      sb_init(&sb);
      sb_printf(&sb, "layout, size %" PRIi64 ", align %d\n.endtype", sz, out_al);
      const char *res = register_pir_type_def(sb.buf);
      sb_free(&sb);
      return res;
    }
    if (sz > 64)
      return emit_opaque_agg_def(sz, elem_al, al, false);

    SBuf fields;
    sb_init(&fields);
    bool force_mem = false;
    int64_t bf_s = -1, bf_e = -1;
    for (Member *m = ty->members; m; m = m->next) {
      if (m->is_bitfield) {
        if (!m->name || m->bit_width <= 0)
          continue;
        int64_t bs = m->offset + (m->bit_offset / 8);
        int64_t be = m->offset + ((m->bit_offset + m->bit_width - 1) / 8);
        if (bf_s >= 0 && bs <= bf_e + 1) {
          if (be > bf_e) bf_e = be;
        } else {
          flush_bf_span(&fields, &bf_s, &bf_e);
          bf_s = bs;
          bf_e = be;
        }
        continue;
      }
      if (m->ty->size <= 0)
        continue;
      flush_bf_span(&fields, &bf_s, &bf_e);
      if (is_sysv_x64 && m->alt_align > 1 && (m->offset % m->alt_align) != 0)
        force_mem = true;
      sb_printf(&fields, "    .at %" PRIi64 ", ", m->offset);
      emit_pir_field_type_ref(&fields, m->ty, 0, depth);
      sb_printf(&fields, "\n");
    }
    flush_bf_span(&fields, &bf_s, &bf_e);

    SBuf sb;
    sb_init(&sb);
    sb_printf(&sb, "layout, size %" PRIi64 ", align %d%s\n%s.endtype",
              sz, lay_al, force_mem ? ", memory" : "", fields.buf ? fields.buf : "");
    const char *inner = register_pir_type_def(sb.buf);
    sb_free(&fields);
    sb_free(&sb);
    if (out_al > lay_al) {
      SBuf wb;
      sb_init(&wb);
      sb_printf(&wb, "struct, align %d\n    .field @%s\n.endtype", out_al, inner);
      const char *outer = register_pir_type_def(wb.buf);
      sb_free(&wb);
      return outer;
    }
    return inner;
  }

  /* TY_UNION */
  SBuf fields;
  sb_init(&fields);
  int64_t max_msz = 0;
  int32_t max_mal = 1;
  int mcnt = 0;
  for (Member *m = ty->members; m; m = m->next) {
    if (m->is_bitfield) {
      if (!m->name || m->bit_width <= 0)
        continue;
      int64_t blen = (m->bit_offset + m->bit_width + 7) / 8;
      if (blen > max_msz) max_msz = blen;
      mcnt++;
      if (sz > 64) continue;
      if (blen == 1) sb_printf(&fields, "    .field i8\n");
      else           sb_printf(&fields, "    .field array(%" PRIi64 ", i8)\n", blen);
      continue;
    }
    if (m->ty->size <= 0)
      continue;
    if (m->ty->size > max_msz) max_msz = m->ty->size;
    int32_t ma = m->is_packed ? 1 : (m->ty->align > 0 ? m->ty->align : 1);
    if (ma > lay_al) ma = lay_al;
    if (ma > max_mal) max_mal = ma;
    mcnt++;
    if (sz > 64) continue;
    sb_printf(&fields, "    .field ");
    emit_pir_field_type_ref(&fields, m->ty, lay_al, depth);
    sb_printf(&fields, "\n");
  }
  if (mcnt == 0) {
    sb_free(&fields);
    SBuf sb;
    sb_init(&sb);
    sb_printf(&sb, "layout, size %" PRIi64 ", align %d\n.endtype", sz, out_al);
    const char *res = register_pir_type_def(sb.buf);
    sb_free(&sb);
    return res;
  }
  if (sz > 64) {
    sb_free(&fields);
    return emit_opaque_agg_def(sz, elem_al, al, false);
  }
  if (max_msz < sz) {
    SBuf pb;
    sb_init(&pb);
    sb_printf(&pb, "layout, size %" PRIi64 ", align 1\n.endtype", sz);
    const char *pad = register_pir_type_def(pb.buf);
    sb_free(&pb);
    sb_printf(&fields, "    .field @%s\n", pad);
  }
  SBuf sb;
  sb_init(&sb);
  sb_printf(&sb, "union");
  if (out_al > max_mal)
    sb_printf(&sb, ", align %d", out_al);
  sb_printf(&sb, "\n%s.endtype", fields.buf ? fields.buf : "");
  const char *res = register_pir_type_def(sb.buf);
  sb_free(&fields);
  sb_free(&sb);
  return res;
}

static const char *get_pir_agg_type_name(Type *ty) {
  return get_pir_agg_type_name_rec(ty, 0, 0);
}

static const char *register_pir_sig(const char *def_str) {
  const char *existing = hashmap_get(&pir_sig_by_def, def_str);
  if (existing)
    return existing;

  if (pir_sig_cnt == pir_sig_cap) {
    pir_sig_cap = pir_sig_cap ? pir_sig_cap * 2 : 32;
    pir_sigs = pir_xrealloc(pir_sigs, (size_t)pir_sig_cap * sizeof(PirSigEntry));
  }
  int id = pir_sig_cnt++;
  char *name = arena_format(&cc1_arena, "S_%d", id);
  char *def = arena_strdup(&cc1_arena, def_str);
  pir_sigs[id].name = name;
  pir_sigs[id].def_str = def;
  hashmap_put(&pir_sig_by_def, def, name);
  return name;
}

/* Unconditional target-agnostic signext/zeroext on i8/i16/i32 (PIR v1.0.0 §4.3).
 * Keep Darwin ARM64 narrow _BitInt(N) guard intact. */
static const char *pir_int_ext_attr(Type *ty) {
  if (!ty || !is_int_class(ty) || is_darwin_a64_bitint_i32_abi(ty))
    return "";
  if (ty->size > 4)
    return "";
  if (ty->kind == TY_BOOL || ty->is_unsigned)
    return " zeroext";
  return " signext";
}

static const char *pir_ret_ext_attr(Type *ty) {
  if (!ty || !is_int_class(ty) || is_darwin_a64_bitint_i32_abi(ty))
    return "";
  if (ty->size > 4)
    return "";
  if (ty->kind == TY_BOOL || ty->is_unsigned)
    return ", zeroext";
  return ", signext";
}

static void format_pir_param_list(SBuf *sb, Type *fnty, Obj *oldstyle_args, bool is_sig) {
  sb_printf(sb, "(");
  bool first = true;

  Type *rty = abi_ret_type(fnty->return_ty);
  bool has_retbuf = is_mem_val_ty(rty) && rty->size > 0;
  if (has_retbuf) {
    sb_printf(sb, "retbuf(@%s) noalias", get_pir_agg_type_name(rty));
    first = false;
  }

  bool use_old = is_sig && fnty->is_oldstyle;
  for (Obj *p = use_old ? oldstyle_args : fnty->param_list; p; p = p->param_next) {
    if (p->ty->size <= 0 && is_agg_ty(p->ty))
      continue;
    if (!first)
      sb_printf(sb, ", ");
    first = false;
    if (is_mem_val_ty(p->ty)) {
      sb_printf(sb, "byval(@%s) noalias", get_pir_agg_type_name(use_old ? unqual(p->ty) : p->ty));
    } else {
      sb_printf(sb, "%s%s", pir_abi_scalar_ty_name(p->ty), pir_int_ext_attr(p->ty));
      if (!use_old && p->ty->kind == TY_PTR && (p->ty->qual & Q_RESTRICT))
        sb_printf(sb, " noalias");
    }
  }
  if (use_old ? is_x64_pir_target() : fnty->is_variadic) {
    if (!first)
      sb_printf(sb, ", ");
    sb_printf(sb, "...");
  }

  sb_printf(sb, ") : %s, cc \"c\"%s",
            has_retbuf ? "void" : pir_ret_ty_name(rty),
            has_retbuf ? "" : pir_ret_ext_attr(rty));
}

static const char *get_pir_sig_for_call(Type *fnty, Obj *call_args) {
  SBuf sb;
  sb_init(&sb);
  format_pir_param_list(&sb, fnty, call_args, true);
  const char *res = register_pir_sig(sb.buf);
  sb_free(&sb);
  return res;
}

/* =========================================================================
 * 5. Per-Function Emitter State
 * ========================================================================= */

typedef struct {
  int id;          /* %t<id>, or -1 if none */
  const char *ty;  /* PIR type name */
} PirVal;

typedef struct {
  Obj *obj;
  int slot_id;       /* %loc_<slot_id> or %p_<slot_id> */
  int vla_save_slot; /* %loc_<vla_save_slot> for stacksave before VLA alloca_dyn, or -1 */
  bool is_byval_param;
  bool is_overaligned_byval; /* byval(@T) copied into over-aligned %loc_<slot_id> in entry */
  bool dbg_emitted;
  const char *pir_ty;
  int64_t size;
  int32_t align;
} LocalInfo;

typedef struct {
  Obj *fn;
  SBuf entry_sb;   /* Entry-block allocas & param stores (strictly dominating!) */
  SBuf body_sb;    /* Function body blocks */
  SBuf cold_sb;    /* Deferred out-of-line cold blocks (e.g. if (unlikely(...))) */
  bool in_cold;
  int next_val;
  int next_blk;
  int next_loc_id;
  bool terminated;

  bool has_retbuf;
  const char *ret_pir_ty;
  int vla_sp_slot; /* Entry slot storing stacksave ptr if fn->dealloc_vla */

  /* Local variable map: Obj* -> LocalInfo* (in current function's linear array) */
  LocalInfo *locals;
  int local_cnt;
  int local_cap;

  /* Pending LHS value for ND_NULL_EXPR inside ND_ARITH_ASSIGN / ND_POST_INCDEC */
  PirVal null_expr_val;
  bool has_null_expr_val;

  /* Local variable currently being brace-initialized by ND_INIT_SEQ */
  Obj *init_seq_var;

  /* Referenced module-level Obj*s (for liveness & extern emission) */
  Obj **refs;
  int ref_cnt;
  int ref_cap;

  /* Debug info & loc tracking */
  int last_file_no;
  int last_line_no;
  const char *dbg_sp_id;
  int dbg_fn_fid;
  int dbg_fn_line;
  SBuf dbg_fn_sb;

  /* Struct TBAA buckets (1..31) emitted in this function */
  uint32_t tbaa_used_buckets;
} FnCtx;

static FnCtx *fc;

static PirVal pir_void_val(void) {
  PirVal v = {-1, "void"};
  return v;
}

static int new_tid(void) {
  return fc->next_val++;
}

static int new_bid(void) {
  return fc->next_blk++;
}

static void fc_add_ref(Obj *obj) {
  if (!obj)
    return;
  if (obj->is_static_lvar) {
    obj->is_live = true;
    return;
  }
  for (int i = 0; i < fc->ref_cnt; i++) {
    if (fc->refs[i] == obj)
      return;
  }
  if (fc->ref_cnt == fc->ref_cap) {
    fc->ref_cap = fc->ref_cap ? fc->ref_cap * 2 : 32;
    fc->refs = pir_xrealloc(fc->refs, (size_t)fc->ref_cap * sizeof(Obj *));
  }
  fc->refs[fc->ref_cnt++] = obj;
}

static void emit_loc_if_needed(Token *tok) {
  if (!opt_g || !tok || !tok->file || fc->terminated)
    return;
  int fno = tok->display_file_no;
  int lno = tok->display_line_no;
  if (fno < 0 || fno >= display_files.len || lno <= 0)
    return;
  if (fno == fc->last_file_no && lno == fc->last_line_no)
    return;
  fc->last_file_no = fno;
  fc->last_line_no = lno;
  ensure_debug_file_cap(fno);
  if (!debug_file_used[fno]) {
    debug_file_used[fno] = true;
    debug_file_id[fno] = debug_files.len;
    strarray_push(&debug_files, display_files.data[fno]);
  }
  if (fc->dbg_sp_id)
    sb_printf(&fc->body_sb, "    .loc %d, %d, 1, scope %s\n", debug_file_id[fno], lno, fc->dbg_sp_id);
  else
    sb_printf(&fc->body_sb, "    .loc %d, %d, 1\n", debug_file_id[fno], lno);
}

static void ensure_open_block(void) {
  if (fc->terminated) {
    int b = new_bid();
    sb_printf(&fc->body_sb, "\ndead_%d:\n", b);
    fc->terminated = false;
  }
}

static void emit_label(const char *lbl) {
  if (!fc->terminated)
    sb_printf(&fc->body_sb, "    jmp %s\n", lbl);
  sb_printf(&fc->body_sb, "\n%s:\n", lbl);
  fc->terminated = false;
}

static void emit_label_id(const char *pfx, int64_t id) {
  char buf[64];
  snprintf(buf, sizeof(buf), "%s_%" PRIi64, pfx, id);
  emit_label(buf);
}

static void emit_jmp(const char *lbl) {
  if (!fc->terminated) {
    sb_printf(&fc->body_sb, "    jmp %s\n", lbl);
    fc->terminated = true;
  }
}

static void emit_jmp_id(const char *pfx, int64_t id) {
  char buf[64];
  snprintf(buf, sizeof(buf), "%s_%" PRIi64, pfx, id);
  emit_jmp(buf);
}

static int32_t clamp_stack_align(int32_t align) {
  if (is_ip16_pir_target() && align >= 65536)
    error("alignment %d exceeds 16-bit target address space", align);
  int32_t max_al = is_ip16_pir_target() ? 32768 : (1 << 20);
  return align_ceil_pow2(align, max_al);
}

static void emit_align_ptr_up(SBuf *sb, const char *dst_name, const char *raw_name,
                              const char *tmp_pfx, int tmp_id, int32_t al) {
  const char *pit = pir_ptr_int_ty();
  uint64_t mask = is_ip16_pir_target() ? (uint16_t)~(uint16_t)(al - 1)
                : is_ilp32_pir_target() ? (uint32_t)~(uint32_t)(al - 1)
                : ~(uint64_t)(al - 1);
  sb_printf(sb, "    %%%s_pi_%d = ptrtoint.%s %s\n", tmp_pfx, tmp_id, pit, raw_name);
  sb_printf(sb, "    %%%s_pa_%d = add.%s %%%s_pi_%d, %d\n",
            tmp_pfx, tmp_id, pit, tmp_pfx, tmp_id, al - 1);
  sb_printf(sb, "    %%%s_pm_%d = and.%s %%%s_pa_%d, 0x%" PRIx64 "\n",
            tmp_pfx, tmp_id, pit, tmp_pfx, tmp_id, mask);
  sb_printf(sb, "    %s = inttoptr.ptr %%%s_pm_%d\n", dst_name, tmp_pfx, tmp_id);
}

/* Allocate a fresh entry-block stack slot (strictly dominates entire function!). */
static int emit_entry_alloca(int64_t bytes, int32_t align) {
  if (bytes <= 0)
    bytes = 1;
  int32_t al = clamp_stack_align(align);
  int id = fc->next_loc_id++;
  if (al > 16) {
    /* Runtime over-alignment beyond 16-byte ABI stack alignment */
    int64_t total = bytes + (int64_t)al - 1;
    char raw_buf[32], dst_buf[32];
    snprintf(raw_buf, sizeof(raw_buf), "%%loc_raw_%d", id);
    snprintf(dst_buf, sizeof(dst_buf), "%%loc_%d", id);
    sb_printf(&fc->entry_sb, "    %s = alloca array(%" PRIi64 ", i8), align 16\n", raw_buf, total);
    emit_align_ptr_up(&fc->entry_sb, dst_buf, raw_buf, "loc", id, al);
  } else {
    sb_printf(&fc->entry_sb, "    %%loc_%d = alloca array(%" PRIi64 ", i8), align %d\n", id, bytes, al);
  }
  return id;
}

static int emit_entry_scalar_alloca(const char *pir_ty, int64_t bytes, int32_t align) {
  int32_t al = clamp_stack_align(align);
  if (al > 16)
    return emit_entry_alloca(bytes > 0 ? bytes : 8, al);
  int id = fc->next_loc_id++;
  sb_printf(&fc->entry_sb, "    %%loc_%d = alloca %s, align %d\n", id, pir_ty, al);
  return id;
}

static LocalInfo *find_local(Obj *var) {
  for (int i = 0; i < fc->local_cnt; i++) {
    if (fc->locals[i].obj == var)
      return &fc->locals[i];
  }
  return NULL;
}

static LocalInfo *register_local(Obj *var, bool is_param) {
  LocalInfo *ex = find_local(var);
  if (ex)
    return ex;

  if (fc->local_cnt == fc->local_cap) {
    fc->local_cap = fc->local_cap ? fc->local_cap * 2 : 64;
    fc->locals = pir_xrealloc(fc->locals, (size_t)fc->local_cap * sizeof(LocalInfo));
  }
  LocalInfo *li = &fc->locals[fc->local_cnt++];
  memset(li, 0, sizeof(*li));
  li->obj = var;
  li->vla_save_slot = -1;
  int32_t al = var->alt_align ? var->alt_align : (var->ty->align > 0 ? var->ty->align : 1);
  li->align = al;
  li->size = var->ty->size > 0 ? var->ty->size : 1;

  if (is_param && is_mem_val_ty(var->ty) && var->ty->size > 0) {
    if (al > abi_agg_align(var->ty)) {
      li->is_overaligned_byval = true;
      li->align = al;
      li->slot_id = emit_entry_alloca(li->size, al);
      li->pir_ty = "ptr";
      return li;
    }
    li->is_byval_param = true;
    li->slot_id = fc->next_loc_id++;
    li->pir_ty = "ptr";
    return li;
  }

  if (is_mem_val_ty(var->ty) || var->ty->kind == TY_ARRAY || var->ty->kind == TY_VLA) {
    if (!is_ilp32_pir_target() && !is_ip16_pir_target() && var->ty->kind == TY_ARRAY && var->ty->size >= 16 && al < 16)
      al = 16;
    li->align = al;
    li->slot_id = emit_entry_alloca(li->size, al);
    li->pir_ty = "ptr";
  } else {
    li->pir_ty = pir_scalar_ty_name(var->ty);
    int32_t min_al = pir_scalar_align(var->ty);
    if ((var->ty->qual & Q_ATOMIC) && li->size > 1 && li->size <= 16 && min_al < (int32_t)li->size)
      min_al = (int32_t)li->size;
    if (al < min_al)
      al = min_al;
    li->align = al;
    li->slot_id = emit_entry_scalar_alloca(li->pir_ty, li->size, al);
  }
  return li;
}

static const char *dbg_emit_func_var(const char *name, Type *ty, int fid, int line,
                                     const char *scope_id, int arg_idx);

static void collect_scope_locals(Scope *sc) {
  if (!sc)
    return;
  for (Obj *v = sc->locals; v; v = v->next) {
    if (v->kind == OBJ_LOCAL) {
      LocalInfo *li = register_local(v, false);
      if (opt_g && fc->dbg_sp_id && !li->dbg_emitted &&
          v->name && v->name[0] && v->name[0] != '.' &&
          !v->is_compound_lit && !v->is_string_lit) {
        li->dbg_emitted = true;
        const char *vid = dbg_emit_func_var(v->name, v->ty, fc->dbg_fn_fid, fc->dbg_fn_line,
                                            fc->dbg_sp_id, 0);
        if (vid)
          sb_printf(&fc->entry_sb, "    .dbg_declare %s, %%loc_%d\n", vid, li->slot_id);
      }
    }
  }
  for (Scope *ch = sc->children; ch; ch = ch->sibling_next)
    collect_scope_locals(ch);
}

/* =========================================================================
 * 6. Expression & Statement Forward Declarations
 * ========================================================================= */

static PirVal gen_expr(Node *node);
static PirVal gen_addr(Node *node);
static void gen_stmt(Node *node);
static void gen_defr(Node *node);

/* =========================================================================
 * 7. Core Scalar / Cast / Memory / Bitfield Helpers
 * ========================================================================= */

static PirVal emit_const_int(const char *ty, uint64_t val) {
  ensure_open_block();
  if (!strcmp(ty, "i8"))
    val &= 0xffULL;
  else if (!strcmp(ty, "i16"))
    val &= 0xffffULL;
  else if (!strcmp(ty, "i32"))
    val &= 0xffffffffULL;
  int r = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = const.%s 0x%" PRIx64 "\n", r, ty, val);
  PirVal v = {r, ty};
  return v;
}

static PirVal emit_const_float(Type *ty, FPVal *fval) {
  ensure_open_block();
  if (ty->kind == TY_FLOAT) {
    int r = new_tid();
    if (fval->chunk32[0] == 0u)
      sb_printf(&fc->body_sb, "    %%t%d = const.f32 0.0\n", r);
    else
      sb_printf(&fc->body_sb, "    %%t%d = const.f32 f32:0x%08" PRIx32 "\n", r, fval->chunk32[0]);
    PirVal v = {r, "f32"};
    return v;
  } else {
    uint64_t bits = 0;
    if (ty->kind == TY_LDOUBLE) {
      double d = (double)fval->ld;
      memcpy(&bits, &d, sizeof(bits));
    } else {
      bits = fval->chunk[0];
    }
    int r = new_tid();
    if (bits == 0u)
      sb_printf(&fc->body_sb, "    %%t%d = const.f64 0.0\n", r);
    else
      sb_printf(&fc->body_sb, "    %%t%d = const.f64 f64:0x%016" PRIx64 "\n", r, bits);
    PirVal v = {r, "f64"};
    return v;
  }
}

static PirVal emit_ptr_add_imm(PirVal base, int64_t off);

static int32_t complex_elem_align(int32_t al, int32_t elem_sz) {
  int32_t eff = al > 0 ? al : 1;
  if (eff > elem_sz)
    eff = elem_sz;
  return align_floor_pow2(eff);
}

static void emit_complex_load(PirVal ptr, Type *cty, int32_t al, PirVal *out_re, PirVal *out_im) {
  ensure_open_block();
  bool is_f32 = (cty->kind == TY_CFLOAT);
  const char *ft = is_f32 ? "f32" : "f64";
  int32_t elem_sz = is_f32 ? 4 : 8;
  int32_t load_al = complex_elem_align(al, elem_sz);
  int r0 = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d\n", r0, ft, ptr.id, load_al);
  PirVal p1 = emit_ptr_add_imm(ptr, elem_sz);
  int r1 = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d\n", r1, ft, p1.id, load_al);
  *out_re = (PirVal){r0, ft};
  *out_im = (PirVal){r1, ft};
}

static PirVal emit_complex_pack(PirVal re, PirVal im, Type *cty) {
  ensure_open_block();
  bool is_f32 = (cty->kind == TY_CFLOAT);
  const char *ft = is_f32 ? "f32" : "f64";
  int32_t elem_sz = is_f32 ? 4 : 8;
  int32_t store_al = complex_elem_align(cty->align, elem_sz);
  int slot = emit_entry_alloca(cty->size, cty->align);
  int p0 = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%loc_%d\n", p0, slot);
  sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %d\n", ft, re.id, p0, store_al);
  PirVal p1 = emit_ptr_add_imm((PirVal){p0, "ptr"}, elem_sz);
  sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %d\n", ft, im.id, p1.id, store_al);
  PirVal res = {p0, "ptr"};
  return res;
}

static PirVal emit_complex_muldiv(NodeKind kind, PirVal lv, int32_t l_al,
                                  PirVal rv, int32_t r_al, Type *cty) {
  PirVal ar, ai, br, bi;
  emit_complex_load(lv, cty, l_al, &ar, &ai);
  emit_complex_load(rv, cty, r_al, &br, &bi);
  bool is_f32 = (cty->kind == TY_CFLOAT);
  const char *fn_name = (kind == ND_MUL) ? (is_f32 ? "__mulsc3" : "__muldc3")
                                         : (is_f32 ? "__divsc3" : "__divdc3");
  if (kind == ND_MUL) {
    if (is_f32) need_mulsc3 = true; else need_muldc3 = true;
  } else {
    if (is_f32) need_divsc3 = true; else need_divdc3 = true;
  }
  (void)get_pir_agg_type_name(is_f32 ? ty_cfloat : ty_cdouble);
  int slot = emit_entry_alloca(cty->size, cty->align);
  int p = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%loc_%d\n", p, slot);
  sb_printf(&fc->body_sb, "    call @%s(%%t%d, %%t%d, %%t%d, %%t%d, %%t%d)\n",
            fn_name, p, ar.id, ai.id, br.id, bi.id);
  PirVal res = {p, "ptr"};
  return res;
}

static PirVal emit_to_bool_i8_al(PirVal v, Type *from_ty, int32_t al) {
  if (is_bitint_mem(from_ty))
    error("unsupported wide _BitInt boolean conversion");
  ensure_open_block();
  if (is_complex(from_ty)) {
    PirVal re, im;
    emit_complex_load(v, from_ty, al, &re, &im);
    const char *ft = (from_ty->kind == TY_CFLOAT) ? "f32" : "f64";
    int c1 = new_tid();
    int c2 = new_tid();
    int r = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = fcmp_une.%s %%t%d, 0.0\n", c1, ft, re.id);
    sb_printf(&fc->body_sb, "    %%t%d = fcmp_une.%s %%t%d, 0.0\n", c2, ft, im.id);
    sb_printf(&fc->body_sb, "    %%t%d = or.i8 %%t%d, %%t%d\n", r, c1, c2);
    PirVal res = {r, "i8"};
    return res;
  }
  int r = new_tid();
  if (is_flonum(from_ty)) {
    const char *ft = (from_ty->kind == TY_FLOAT) ? "f32" : "f64";
    sb_printf(&fc->body_sb, "    %%t%d = fcmp_une.%s %%t%d, 0.0\n", r, ft, v.id);
  } else if (is_ptr(from_ty) || is_decay_ty(from_ty)) {
    sb_printf(&fc->body_sb, "    %%t%d = cmp_ne.ptr %%t%d, 0\n", r, v.id);
  } else {
    sb_printf(&fc->body_sb, "    %%t%d = cmp_ne.%s %%t%d, 0\n", r, v.ty, v.id);
  }
  PirVal res = {r, "i8"};
  return res;
}

static int pir_ty_bits(const char *t) {
  if (!strcmp(t, "i8")) return 8;
  if (!strcmp(t, "i16")) return 16;
  if (!strcmp(t, "i32") || !strcmp(t, "f32")) return 32;
  if (!strcmp(t, "ptr")) return pir_ptr_size() * 8;
  if (!strcmp(t, "i64") || !strcmp(t, "f64")) return 64;
  if (!strcmp(t, "i128")) return 128;
  return 64;
}

static PirVal emit_loc_ptr(int slot_id) {
  int p = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%loc_%d\n", p, slot_id);
  PirVal v = {p, "ptr"};
  return v;
}

static PirVal emit_bitint_norm_sb(SBuf *sb, const char *val_ref, const char *val_ty, Type *ty, int fallback_id) {
  if (!ty || ty->kind != TY_BITINT || ty->bit_cnt > 64) {
    PirVal res = {fallback_id, val_ty};
    return res;
  }
  int db = pir_ty_bits(val_ty);
  if ((int)ty->bit_cnt >= db) {
    PirVal res = {fallback_id, val_ty};
    return res;
  }
  int sh = db - (int)ty->bit_cnt;
  int t1 = new_tid();
  int t2 = new_tid();
  sb_printf(sb, "    %%t%d = shl.%s %s, %d\n", t1, val_ty, val_ref, sh);
  sb_printf(sb, "    %%t%d = %s.%s %%t%d, %d\n",
            t2, ty->is_unsigned ? "shr" : "sar", val_ty, t1, sh);
  PirVal res = {t2, val_ty};
  return res;
}

static PirVal emit_bitint_norm(PirVal v, Type *ty) {
  if (!ty || ty->kind != TY_BITINT || ty->bit_cnt > 64 || (int)ty->bit_cnt >= pir_ty_bits(v.ty))
    return v;
  char ref[32];
  snprintf(ref, sizeof(ref), "%%t%d", v.id);
  return emit_bitint_norm_sb(&fc->body_sb, ref, v.ty, ty, v.id);
}

static PirVal emit_cast_val(PirVal v, Type *from_ty, Type *to_ty);

static PirVal emit_cast_val_al(PirVal v, Type *from_ty, Type *to_ty, int32_t from_al) {
  ensure_open_block();
  if (to_ty->kind == TY_VOID)
    return pir_void_val();
  if (is_bitint_mem(from_ty) || is_bitint_mem(to_ty)) {
    if (is_bitint_mem(from_ty) && is_bitint_mem(to_ty) &&
        from_ty->bit_cnt == to_ty->bit_cnt)
      return v;
    error("wide _BitInt(>64) conversions are not yet supported in PIR backend");
  }
  if (is_complex(to_ty)) {
    Type *dst_elem = complex_elem_ty(to_ty);
    if (is_complex(from_ty)) {
      Type *src_elem = complex_elem_ty(from_ty);
      if ((from_ty->kind == TY_CFLOAT) == (to_ty->kind == TY_CFLOAT))
        return v;
      PirVal re, im;
      emit_complex_load(v, from_ty, from_al, &re, &im);
      re = emit_cast_val(re, src_elem, dst_elem);
      im = emit_cast_val(im, src_elem, dst_elem);
      return emit_complex_pack(re, im, to_ty);
    }
    PirVal re = emit_cast_val(v, from_ty, dst_elem);
    FPVal zero = {0};
    PirVal im = emit_const_float(dst_elem, &zero);
    return emit_complex_pack(re, im, to_ty);
  }
  if (is_complex(from_ty)) {
    if (to_ty->kind == TY_BOOL)
      return emit_to_bool_i8_al(v, from_ty, from_al);
    Type *src_elem = complex_elem_ty(from_ty);
    PirVal re, im;
    emit_complex_load(v, from_ty, from_al, &re, &im);
    (void)im;
    return emit_cast_val(re, src_elem, to_ty);
  }
  if (is_mem_val_ty(to_ty))
    return v;
  if (to_ty->kind == TY_BOOL)
    return emit_to_bool_i8_al(v, from_ty, from_al);

  const char *src_t = v.ty;
  const char *dst_t = pir_scalar_ty_name(to_ty);

  /* Pointer <-> Integer / Pointer */
  if (is_ptr(to_ty) || is_decay_ty(to_ty)) {
    if (!strcmp(src_t, "ptr"))
      return v;
    /* Int -> Ptr */
    int sb = pir_ty_bits(src_t);
    int pb = pir_ptr_size() * 8;
    const char *pit = pir_ptr_int_ty();
    int cur = v.id;
    if (sb < pb) {
      int w = new_tid();
      bool is_u = from_ty->is_unsigned || from_ty->kind == TY_BOOL;
      sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d\n", w, is_u ? "zext" : "sext", pit, cur);
      cur = w;
    } else if (sb > pb) {
      int w = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = trunc.%s %%t%d\n", w, pit, cur);
      cur = w;
    }
    int r = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = inttoptr.ptr %%t%d\n", r, cur);
    PirVal res = {r, "ptr"};
    return res;
  }

  if (!strcmp(src_t, "ptr")) {
    /* Ptr -> Int */
    const char *pit = pir_ptr_int_ty();
    int pb = pir_ptr_size() * 8;
    int db = pir_ty_bits(dst_t);
    int pi = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = ptrtoint.%s %%t%d\n", pi, pit, v.id);
    if (!strcmp(dst_t, pit)) {
      PirVal res = {pi, pit};
      return emit_bitint_norm(res, to_ty);
    }
    int r = new_tid();
    if (db < pb)
      sb_printf(&fc->body_sb, "    %%t%d = trunc.%s %%t%d\n", r, dst_t, pi);
    else
      sb_printf(&fc->body_sb, "    %%t%d = zext.%s %%t%d\n", r, dst_t, pi);
    PirVal res = {r, dst_t};
    return emit_bitint_norm(res, to_ty);
  }

  /* Float <-> Float */
  if (is_flonum(from_ty) && is_flonum(to_ty)) {
    if (!strcmp(src_t, dst_t))
      return v;
    int r = new_tid();
    if (!strcmp(src_t, "f32") && !strcmp(dst_t, "f64"))
      sb_printf(&fc->body_sb, "    %%t%d = fpext.f64 %%t%d\n", r, v.id);
    else
      sb_printf(&fc->body_sb, "    %%t%d = fptrunc.f32 %%t%d\n", r, v.id);
    PirVal res = {r, dst_t};
    return res;
  }

  /* Int -> Float */
  if (!is_flonum(from_ty) && is_flonum(to_ty)) {
    int r = new_tid();
    bool is_u = from_ty->is_unsigned || from_ty->kind == TY_BOOL;
    sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d\n", r, is_u ? "uitofp" : "sitofp", dst_t, v.id);
    PirVal res = {r, dst_t};
    return res;
  }

  /* Float -> Int */
  if (is_flonum(from_ty) && !is_flonum(to_ty)) {
    bool is_u = to_ty->is_unsigned;
    /* ISO C99/C17 §6.3.1.4p1: out-of-range/NaN float->int conversion is UB -> [unsafe].
     * For i8/i16, convert to i32 first then truncate (matches C/ARM64/x86). */
    if (!strcmp(dst_t, "i8") || !strcmp(dst_t, "i16")) {
      int w = new_tid();
      int r = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = %s.i32 %%t%d [unsafe]\n",
                w, is_u ? "fptoui" : "fptosi", v.id);
      sb_printf(&fc->body_sb, "    %%t%d = trunc.%s %%t%d\n", r, dst_t, w);
      PirVal res = {r, dst_t};
      return emit_bitint_norm(res, to_ty);
    }
    int r = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d [unsafe]\n",
              r, is_u ? "fptoui" : "fptosi", dst_t, v.id);
    PirVal res = {r, dst_t};
    return emit_bitint_norm(res, to_ty);
  }

  /* Int -> Int */
  int sb = pir_ty_bits(src_t);
  int db = pir_ty_bits(dst_t);
  PirVal cur = v;
  if (sb < db) {
    int r = new_tid();
    bool is_u = from_ty->is_unsigned || from_ty->kind == TY_BOOL;
    sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d\n", r, is_u ? "zext" : "sext", dst_t, cur.id);
    cur.id = r;
    cur.ty = dst_t;
  } else if (sb > db) {
    int r = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = trunc.%s %%t%d\n", r, dst_t, cur.id);
    cur.id = r;
    cur.ty = dst_t;
  }

  /* Narrow _BitInt normalization if destination is sub-storage _BitInt(N) */
  return emit_bitint_norm(cur, to_ty);
}

static PirVal emit_cast_val(PirVal v, Type *from_ty, Type *to_ty) {
  return emit_cast_val_al(v, from_ty, to_ty, from_ty->align);
}

typedef struct {
  int b_fast;
  int b_slow;
  int b_done;
} AtomicAlignBlocks;

static AtomicAlignBlocks emit_atomic_align_begin(PirVal addr, int64_t sz, const char *pfx) {
  need_atomic_lock_helpers = true;
  AtomicAlignBlocks ab = {new_bid(), new_bid(), new_bid()};
  const char *pit = pir_ptr_int_ty();
  int pi = new_tid(), mis = new_tid(), is_mis = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = ptrtoint.%s %%t%d\n", pi, pit, addr.id);
  sb_printf(&fc->body_sb, "    %%t%d = and.%s %%t%d, %" PRIi64 "\n", mis, pit, pi, sz - 1);
  sb_printf(&fc->body_sb, "    %%t%d = cmp_ne.%s %%t%d, 0\n", is_mis, pit, mis);
  sb_printf(&fc->body_sb, "    br %%t%d, %s_slow_%d, %s_fast_%d\n",
            is_mis, pfx, ab.b_slow, pfx, ab.b_fast);
  fc->terminated = true;
  sb_printf(&fc->body_sb, "\n%s_fast_%d:\n", pfx, ab.b_fast);
  fc->terminated = false;
  return ab;
}

static void emit_atomic_align_slow(const AtomicAlignBlocks *ab, const char *pfx, int fast_val) {
  if (fast_val >= 0)
    sb_printf(&fc->body_sb, "    jmp %s_done_%d(%%t%d)\n", pfx, ab->b_done, fast_val);
  else
    sb_printf(&fc->body_sb, "    jmp %s_done_%d\n", pfx, ab->b_done);
  fc->terminated = true;
  sb_printf(&fc->body_sb, "\n%s_slow_%d:\n", pfx, ab->b_slow);
  fc->terminated = false;
}

static void emit_atomic_align_end(const AtomicAlignBlocks *ab, const char *pfx,
                                  int slow_val, int done_val, const char *done_ty) {
  if (slow_val >= 0)
    sb_printf(&fc->body_sb, "    jmp %s_done_%d(%%t%d)\n", pfx, ab->b_done, slow_val);
  else
    sb_printf(&fc->body_sb, "    jmp %s_done_%d\n", pfx, ab->b_done);
  fc->terminated = true;
  if (done_val >= 0)
    sb_printf(&fc->body_sb, "\n%s_done_%d (%%t%d: %s):\n", pfx, ab->b_done, done_val, done_ty);
  else
    sb_printf(&fc->body_sb, "\n%s_done_%d:\n", pfx, ab->b_done);
  fc->terminated = false;
}

typedef enum { AT_LOAD, AT_STORE, AT_EXCH } AtomicOp;

static const char *pir_order_str(uint8_t ord, bool is_load, bool is_store) {
  if (is_load && !is_store) {
    if (ord == 1) return "relaxed";
    if (ord == 2) return "acquire";
    return "seq_cst";
  }
  if (is_store && !is_load) {
    if (ord == 1) return "relaxed";
    if (ord == 3) return "release";
    return "seq_cst";
  }
  switch (ord) {
  case 1: return "relaxed";
  case 2: return "acquire";
  case 3: return "release";
  case 4: return "acq_rel";
  default: return "seq_cst";
  }
}

static const char *pir_cas_fail_order_str(uint8_t ord) {
  if (ord == 1 || ord == 3) return "relaxed";
  if (ord == 2 || ord == 4) return "acquire";
  return "seq_cst";
}

static bool is_known_aligned_atomic_lval_ex(Node *n, int64_t sz, bool allow_struct_ptr);

static bool is_known_aligned_atomic_ptr_ex(Node *ptr, int64_t sz, bool allow_struct_ptr) {
  if (!ptr || sz <= 1 || sz > 8)
    return false;
  while (ptr && ptr->kind == ND_CAST && is_ptr(ptr->ty) && ptr->m.lhs && ptr->m.lhs->ty) {
    if (!is_ptr(ptr->m.lhs->ty) && !is_array(ptr->m.lhs->ty))
      return false;
    ptr = ptr->m.lhs;
  }
  if (!ptr || !ptr->ty)
    return false;
  if (ptr->kind == ND_ADDR)
    return is_known_aligned_atomic_lval_ex(ptr->m.lhs, sz, allow_struct_ptr);
  if (is_array(ptr->ty))
    return is_known_aligned_atomic_lval_ex(ptr, sz, allow_struct_ptr);
  if (ptr->kind == ND_ADD || ptr->kind == ND_SUB) {
    Node *l = ptr->m.lhs, *r = ptr->m.rhs;
    Node *ptr_op = (l && l->ty && (is_ptr(l->ty) || is_array(l->ty))) ? l
                 : (ptr->kind == ND_ADD && r && r->ty && (is_ptr(r->ty) || is_array(r->ty))) ? r : NULL;
    if (!ptr_op || !ptr_op->ty->base || ptr_op->ty->base->size <= 0 ||
        (ptr_op->ty->base->size % sz) != 0)
      return false;
    return is_known_aligned_atomic_ptr_ex(ptr_op, sz, allow_struct_ptr);
  }
  if (allow_struct_ptr && is_ptr(ptr->ty) && ptr->ty->base &&
      (ptr->ty->base->kind == TY_STRUCT || ptr->ty->base->kind == TY_UNION) &&
      ptr->ty->base->align >= sz) {
    return true;
  }
  return false;
}

static bool is_known_aligned_atomic_lval_ex(Node *n, int64_t sz, bool allow_struct_ptr) {
  if (!n || sz <= 1 || sz > 8)
    return false;
  if (n->kind == ND_DEREF)
    return is_known_aligned_atomic_ptr_ex(n->m.lhs, sz, allow_struct_ptr);
  if (n->kind == ND_VAR && n->m.var) {
    Obj *v = n->m.var;
    if (v->kind == OBJ_INDIR)
      return false;
    int32_t al = v->alt_align ? v->alt_align : (v->ty->align > 0 ? v->ty->align : 1);
    if ((v->ty->qual & Q_ATOMIC) && al < (int32_t)sz)
      al = (int32_t)sz;
    return al >= sz;
  }
  if (n->kind == ND_MEMBER && n->m.member && n->m.lhs) {
    Member *m = n->m.member;
    if (m->is_packed || m->offset < 0 || (m->offset % sz) != 0)
      return false;
    return is_known_aligned_atomic_lval_ex(n->m.lhs, sz, true);
  }
  return false;
}

static bool is_known_aligned_atomic_lval(Node *n, int64_t sz) {
  return is_known_aligned_atomic_lval_ex(n, sz, false);
}

static bool is_known_aligned_atomic_ptr(Node *ptr, int64_t sz) {
  return is_known_aligned_atomic_ptr_ex(ptr, sz, false);
}

static void emit_atomic_scalar_raw(AtomicOp op, int dst_tid, const char *pt,
                                   int val_tid, const char *addr_expr, uint8_t order) {
  bool is_fp = !strcmp(pt, "f32") || !strcmp(pt, "f64");
  const char *it = is_fp ? (!strcmp(pt, "f32") ? "i32" : "i64") : pt;
  int raw_val = val_tid;
  if (is_fp && op != AT_LOAD) {
    raw_val = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = bitcast.%s %%t%d\n", raw_val, it, val_tid);
  }
  int raw_dst = (is_fp && op != AT_STORE) ? new_tid() : dst_tid;
  if (op == AT_LOAD)
    sb_printf(&fc->body_sb, "    %%t%d = atomic_load.%s %s [%s]\n",
              raw_dst, it, addr_expr, pir_order_str(order, true, false));
  else if (op == AT_STORE)
    sb_printf(&fc->body_sb, "    atomic_store.%s %%t%d, %s [%s]\n",
              it, raw_val, addr_expr, pir_order_str(order, false, true));
  else
    sb_printf(&fc->body_sb, "    %%t%d = atomic_rmw.xchg.%s %s, %%t%d [%s]\n",
              raw_dst, it, addr_expr, raw_val, pir_order_str(order, true, true));
  if (is_fp && op != AT_STORE)
    sb_printf(&fc->body_sb, "    %%t%d = bitcast.%s %%t%d\n", dst_tid, pt, raw_dst);
}

static void emit_atomic_lock_call(AtomicOp op, int addr_id, int src_id, int dst_id, int64_t sz) {
  need_atomic_lock_helpers = true;
  int sz_id = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = const.%s %" PRIi64 "\n", sz_id, pir_ptr_int_ty(), sz);
  if (op == AT_LOAD)
    sb_printf(&fc->body_sb, "    call @__pir_atomic_copy_n(%%t%d, %%t%d, %%t%d, %%t%d)\n",
              addr_id, dst_id, addr_id, sz_id);
  else if (op == AT_STORE)
    sb_printf(&fc->body_sb, "    call @__pir_atomic_copy_n(%%t%d, %%t%d, %%t%d, %%t%d)\n",
              addr_id, addr_id, src_id, sz_id);
  else
    sb_printf(&fc->body_sb, "    call @__pir_atomic_exch_n(%%t%d, %%t%d, %%t%d, %%t%d)\n",
              addr_id, src_id, dst_id, sz_id);
}

static int emit_atomic_scalar_op(AtomicOp op, PirVal addr, int val_tid, const char *pt,
                                 int64_t sz, uint8_t order, bool known_aligned) {
  char abuf[32];
  snprintf(abuf, sizeof(abuf), "%%t%d", addr.id);
  int r = (op != AT_STORE) ? new_tid() : -1;
  if (sz > 1 && sz <= 16 && !known_aligned) {
    AtomicAlignBlocks ab = emit_atomic_align_begin(addr, sz, "at");
    int rf = (op != AT_STORE) ? new_tid() : -1;
    emit_atomic_scalar_raw(op, rf, pt, val_tid, abuf, order);
    emit_atomic_align_slow(&ab, "at", rf);
    PirVal np = pir_void_val(), op_p = pir_void_val();
    if (op != AT_LOAD) {
      np = emit_loc_ptr(emit_entry_scalar_alloca(pt, sz, (int32_t)sz));
      sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %" PRIi64 "\n", pt, val_tid, np.id, sz);
    }
    if (op != AT_STORE)
      op_p = emit_loc_ptr(emit_entry_scalar_alloca(pt, sz, (int32_t)sz));
    emit_atomic_lock_call(op, addr.id, np.id, op_p.id, sz);
    int rs = -1;
    if (op != AT_STORE) {
      rs = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %" PRIi64 "\n", rs, pt, op_p.id, sz);
    }
    emit_atomic_align_end(&ab, "at", rs, r, pt);
  } else {
    emit_atomic_scalar_raw(op, r, pt, val_tid, abuf, order);
  }
  return r;
}

static bool node_has_union_access(Node *n) {
  for (int depth = 0; n && depth < 64; ++depth) {
    if (n->ty && n->ty->kind == TY_UNION)
      return true;
    if (n->kind == ND_MEMBER) {
      if (n->m.lhs && n->m.lhs->ty && n->m.lhs->ty->kind == TY_UNION)
        return true;
      n = n->m.lhs;
      continue;
    }
    if (n->kind == ND_DEREF || n->kind == ND_ADDR || n->kind == ND_CAST) {
      n = n->m.lhs;
      continue;
    }
    if (n->kind == ND_COMMA || n->kind == ND_CHAIN) {
      n = n->m.rhs;
      continue;
    }
    if (n->kind == ND_STMT_EXPR && n->blk.result && n->blk.result->m.lhs) {
      n = n->blk.result->m.lhs;
      continue;
    }
    if (n->kind == ND_COND)
      return node_has_union_access(n->ctrl.then) || node_has_union_access(n->ctrl.els);
    if (n->kind == ND_ADD || n->kind == ND_SUB) {
      Node *l = n->m.lhs, *r = n->m.rhs;
      if (l && l->ty && (is_ptr(l->ty) || is_array(l->ty))) {
        n = l;
        continue;
      }
      if (n->kind == ND_ADD && r && r->ty && (is_ptr(r->ty) || is_array(r->ty))) {
        n = r;
        continue;
      }
    }
    break;
  }
  return false;
}

/* =========================================================================
 * 7b. Sound Struct-Type TBAA Buckets (1..31, encoded as (bucket<<3)|scalar)
 * ========================================================================= */

static uint64_t *tbaa_unsafe_keys;
static size_t tbaa_unsafe_cap;
static size_t tbaa_unsafe_len;

static uintptr_t *tbaa_seen_types;
static size_t tbaa_seen_cap;
static size_t tbaa_seen_len;

static uintptr_t *tbaa_deep_unsafe_types;
static size_t tbaa_deep_unsafe_cap;
static size_t tbaa_deep_unsafe_len;

static Type **tbaa_pending_unsafe_types;
static size_t tbaa_pending_unsafe_cap;
static size_t tbaa_pending_unsafe_len;

static uint32_t tbaa_emitted_buckets;
static uint32_t tbaa_retroactive_unsafe_buckets;
static Scope *tbaa_file_scope;

static uint64_t tbaa_fnv_bytes(uint64_t h, const void *p, size_t n) {
  const unsigned char *s = (const unsigned char *)p;
  for (size_t i = 0; i < n; i++) {
    h ^= (uint64_t)s[i];
    h *= UINT64_C(1099511628211);
  }
  return h;
}

static uint64_t tbaa_fnv_u64(uint64_t h, uint64_t v) {
  unsigned char b[8];
  for (int i = 0; i < 8; i++)
    b[i] = (unsigned char)((v >> (unsigned)(i * 8)) & 0xffu);
  return tbaa_fnv_bytes(h, b, 8);
}

static Type *tbaa_canon_record(Type *rec) {
  for (int hops = 0; rec && hops < 16; hops++) {
    if (rec->origin && rec->origin != rec &&
        rec->origin->kind == rec->kind && rec->origin->members)
      rec = rec->origin;
    else
      break;
  }
  return rec;
}

static Type *tbaa_canon_struct(Type *st) {
  return tbaa_canon_record(st);
}

/* 100% deterministic struct fingerprint (never hashes pointer addresses). */
static uint64_t tbaa_struct_key(Type *st) {
  st = tbaa_canon_struct(st);
  uint64_t h = UINT64_C(14695981039346656037);
  if (st->tag && st->tag->loc && st->tag->len > 0) {
    h = tbaa_fnv_u64(h, 1u);
    h = tbaa_fnv_bytes(h, st->tag->loc, (size_t)st->tag->len);
    h = tbaa_fnv_u64(h, 0xffu);
  } else {
    h = tbaa_fnv_u64(h, 0u);
  }
  h = tbaa_fnv_u64(h, (uint64_t)st->size);
  h = tbaa_fnv_u64(h, (uint64_t)(uint32_t)st->align);
  uint32_t mcnt = 0;
  for (Member *m = st->members; m; m = m->next) {
    if (mcnt < 64u) {
      h = tbaa_fnv_u64(h, (uint64_t)m->offset);
      h = tbaa_fnv_u64(h, m->ty ? (uint64_t)(uint32_t)m->ty->kind : 0u);
      h = tbaa_fnv_u64(h, m->ty ? (uint64_t)m->ty->size : 0u);
      h = tbaa_fnv_u64(h, m->is_bitfield ? 1u : 0u);
      if (m->name && m->name->loc && m->name->len > 0) {
        h = tbaa_fnv_bytes(h, m->name->loc, (size_t)m->name->len);
        h = tbaa_fnv_u64(h, 0xfeu);
      }
    }
    mcnt++;
  }
  h = tbaa_fnv_u64(h, (uint64_t)mcnt);
  return h == 0u ? 1u : h;
}

static uint8_t tbaa_bucket_for_key(uint64_t key) {
  uint64_t x = key ^ (key >> 33u);
  x *= UINT64_C(0xff51afd7ed558ccd);
  x ^= (x >> 33u);
  return (uint8_t)((x % 31u) + 1u);
}

static bool tbaa_unsafe_contains(uint64_t key) {
  if (!tbaa_unsafe_keys || tbaa_unsafe_cap == 0 || key == 0u)
    return false;
  size_t mask = tbaa_unsafe_cap - 1;
  size_t idx = (size_t)(key ^ (key >> 32u)) & mask;
  for (;;) {
    uint64_t cur = tbaa_unsafe_keys[idx];
    if (cur == 0u)
      return false;
    if (cur == key)
      return true;
    idx = (idx + 1) & mask;
  }
}

static void tbaa_mark_key_unsafe(uint64_t key) {
  if (key == 0u)
    return;
  if (tbaa_unsafe_len * 2 >= tbaa_unsafe_cap) {
    size_t ncap = tbaa_unsafe_cap ? tbaa_unsafe_cap * 2 : 64;
    uint64_t *nkeys = calloc(ncap, sizeof(uint64_t));
    if (!nkeys)
      error("out of memory");
    size_t nmask = ncap - 1;
    for (size_t i = 0; i < tbaa_unsafe_cap; i++) {
      uint64_t k = tbaa_unsafe_keys[i];
      if (k == 0u)
        continue;
      size_t j = (size_t)(k ^ (k >> 32u)) & nmask;
      while (nkeys[j] != 0u)
        j = (j + 1) & nmask;
      nkeys[j] = k;
    }
    free(tbaa_unsafe_keys);
    tbaa_unsafe_keys = nkeys;
    tbaa_unsafe_cap = ncap;
  }
  size_t mask = tbaa_unsafe_cap - 1;
  size_t idx = (size_t)(key ^ (key >> 32u)) & mask;
  for (;;) {
    uint64_t cur = tbaa_unsafe_keys[idx];
    if (cur == key)
      return;
    if (cur == 0u) {
      tbaa_unsafe_keys[idx] = key;
      tbaa_unsafe_len++;
      uint8_t b = tbaa_bucket_for_key(key);
      if ((tbaa_emitted_buckets & (1u << b)) != 0u)
        tbaa_retroactive_unsafe_buckets |= (1u << b);
      return;
    }
    idx = (idx + 1) & mask;
  }
}

static bool tbaa_ptrset_add(uintptr_t **tbl, size_t *cap, size_t *len, const void *ptr) {
  uintptr_t p = (uintptr_t)ptr;
  if (p == 0u)
    return false;
  if ((*len) * 2 >= *cap) {
    size_t ncap = *cap ? (*cap) * 2 : 256;
    uintptr_t *ntbl = calloc(ncap, sizeof(uintptr_t));
    if (!ntbl)
      error("out of memory");
    size_t nmask = ncap - 1;
    for (size_t i = 0; i < *cap; i++) {
      uintptr_t v = (*tbl)[i];
      if (v == 0u)
        continue;
      size_t j = (size_t)((v >> 4u) ^ (v >> 13u)) & nmask;
      while (ntbl[j] != 0u)
        j = (j + 1) & nmask;
      ntbl[j] = v;
    }
    free(*tbl);
    *tbl = ntbl;
    *cap = ncap;
  }
  size_t mask = (*cap) - 1;
  size_t idx = (size_t)((p >> 4u) ^ (p >> 13u)) & mask;
  for (;;) {
    uintptr_t cur = (*tbl)[idx];
    if (cur == p)
      return false;
    if (cur == 0u) {
      (*tbl)[idx] = p;
      (*len)++;
      return true;
    }
    idx = (idx + 1) & mask;
  }
}

static bool tbaa_seen_type_add(Type *ty) {
  return tbaa_ptrset_add(&tbaa_seen_types, &tbaa_seen_cap, &tbaa_seen_len, ty);
}

static bool tbaa_deep_unsafe_add(Type *ty) {
  return tbaa_ptrset_add(&tbaa_deep_unsafe_types, &tbaa_deep_unsafe_cap,
                         &tbaa_deep_unsafe_len, ty);
}

static void tbaa_pending_unsafe_push(Type *ty) {
  if (!ty || ty->kind != TY_STRUCT)
    return;
  for (size_t i = 0; i < tbaa_pending_unsafe_len; i++) {
    if (tbaa_pending_unsafe_types[i] == ty)
      return;
  }
  if (tbaa_pending_unsafe_len == tbaa_pending_unsafe_cap) {
    size_t ncap = tbaa_pending_unsafe_cap ? tbaa_pending_unsafe_cap * 2 : 16;
    Type **ntbl = realloc(tbaa_pending_unsafe_types, ncap * sizeof(Type *));
    if (!ntbl)
      error("out of memory");
    tbaa_pending_unsafe_types = ntbl;
    tbaa_pending_unsafe_cap = ncap;
  }
  tbaa_pending_unsafe_types[tbaa_pending_unsafe_len++] = ty;
}

static Type *tbaa_unwrap_array(Type *ty) {
  for (int d = 0; ty && d < 32; d++) {
    if (ty->kind == TY_ARRAY || ty->kind == TY_ARRAY_INCMP || ty->kind == TY_VLA)
      ty = ty->base;
    else
      break;
  }
  return ty;
}

/* Mark a record (union or unsafe struct) and every struct transitively
 * embedded by value (directly or via arrays) inside it as unsafe.
 * Does NOT cross pointers (TY_PTR): a pointer field `struct T *p` inside a
 * union/cast-struct does not overlap the pointee `struct T`. */
static void tbaa_mark_record_unsafe_deep(Type *rec, int depth) {
  if (!rec || depth > 64)
    return;
  rec = tbaa_unwrap_array(rec);
  if (!rec || (rec->kind != TY_STRUCT && rec->kind != TY_UNION))
    return;
  if (!rec->members) {
    if (rec->kind == TY_STRUCT)
      tbaa_pending_unsafe_push(rec);
    return;
  }
  rec = tbaa_canon_record(rec);
  if (!rec || !rec->members)
    return;
  if (!tbaa_deep_unsafe_add(rec))
    return;
  if (rec->kind == TY_STRUCT && rec->size > 0)
    tbaa_mark_key_unsafe(tbaa_struct_key(rec));
  for (Member *m = rec->members; m; m = m->next) {
    Type *mt = tbaa_unwrap_array(m->ty);
    if (mt && (mt->kind == TY_STRUCT || mt->kind == TY_UNION))
      tbaa_mark_record_unsafe_deep(mt, depth + 1);
  }
}

static void tbaa_mark_struct_unsafe(Type *st) {
  if (!st || st->kind != TY_STRUCT)
    return;
  tbaa_mark_record_unsafe_deep(st, 0);
}

static void tbaa_drain_pending_unsafe(void) {
  size_t w = 0;
  for (size_t i = 0; i < tbaa_pending_unsafe_len; i++) {
    Type *st = tbaa_pending_unsafe_types[i];
    if (st && st->members)
      tbaa_mark_record_unsafe_deep(st, 0);
    else if (st)
      tbaa_pending_unsafe_types[w++] = st;
  }
  tbaa_pending_unsafe_len = w;
}

static Type *tbaa_unwrap_ptr_record_depth(Type *ty, int *depth_out) {
  if (depth_out)
    *depth_out = 0;
  if (!ty)
    return NULL;
  int depth = 0;
  for (int d = 0; ty && d < 16; d++) {
    if (ty->kind == TY_PTR || ty->kind == TY_ARRAY ||
        ty->kind == TY_ARRAY_INCMP || ty->kind == TY_VLA) {
      depth++;
      ty = ty->base;
    } else {
      break;
    }
  }
  if (depth > 0 && ty && (ty->kind == TY_STRUCT || ty->kind == TY_UNION)) {
    if (depth_out)
      *depth_out = depth;
    return ty;
  }
  return NULL;
}

static Type *tbaa_unwrap_ptr_record(Type *ty) {
  return tbaa_unwrap_ptr_record_depth(ty, NULL);
}

static bool tbaa_is_generic_ptr_or_int(Type *ty) {
  if (!ty)
    return false;
  if (is_integer(ty))
    return ty->size >= pir_ptr_size();
  if (ty->kind == TY_PTR || ty->kind == TY_ARRAY || ty->kind == TY_ARRAY_INCMP) {
    Type *b = ty->base;
    if (!b)
      return false;
    return b->kind == TY_VOID || b->kind == TY_CHAR || b->kind == TY_PCHAR;
  }
  return false;
}

/* Scan types to discover unions (whose value-embedded structs must be marked
 * unsafe transitively). Under C99 strict aliasing (6.5p7), a struct `Outer`
 * embedding a nested struct `Inner`, array, flexible array, or union `U` stays
 * sound:
 *   - Direct fields of `Outer` occupy offsets strictly disjoint from `Inner`/`U`.
 *   - Member accesses inside `Inner` (`outer->in.x` or `outer->anon_x`) have
 *     innermost base type `Inner`, so they share `Inner`'s bucket with `ip->x`.
 *   - Member accesses through any union (`outer->u.x` or anonymous union) get
 *     `tbaa = 0` via `node_has_union_access`, and every struct value-embedded
 *     inside any union is transitively marked unsafe (bucket 0). */
static void tbaa_scan_type(Type *ty, int depth) {
  if (!ty || depth > 64)
    return;
  if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
    ty = tbaa_canon_record(ty);
    if (!ty || !ty->members)
      return;
  }
  if (!tbaa_seen_type_add(ty))
    return;

  if (ty->kind == TY_PTR || ty->kind == TY_ARRAY ||
      ty->kind == TY_ARRAY_INCMP || ty->kind == TY_VLA) {
    tbaa_scan_type(ty->base, depth + 1);
    return;
  }
  if (ty->kind == TY_FUNC || ty->kind == TY_FUNC_INCMP) {
    tbaa_scan_type(ty->return_ty, depth + 1);
    for (Obj *p = ty->param_list; p; p = p->param_next)
      tbaa_scan_type(p->ty, depth + 1);
    return;
  }
  if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
    if (ty->kind == TY_UNION)
      tbaa_mark_record_unsafe_deep(ty, 0);
    for (Member *m = ty->members; m; m = m->next)
      tbaa_scan_type(m->ty, depth + 1);
  }
}

typedef struct {
  Obj *var;
  Type *first_st;
  uint64_t first_key;
} TbaaVarCastEntry;

typedef struct {
  TbaaVarCastEntry inline_buf[64];
  TbaaVarCastEntry *data;
  int len;
  int cap;
} TbaaVarCastCtx;

static void tbaa_vctx_init(TbaaVarCastCtx *vctx) {
  vctx->data = vctx->inline_buf;
  vctx->len = 0;
  vctx->cap = 64;
}

static void tbaa_vctx_free(TbaaVarCastCtx *vctx) {
  if (vctx->data && vctx->data != vctx->inline_buf)
    free(vctx->data);
  vctx->data = NULL;
  vctx->len = 0;
  vctx->cap = 0;
}

static void tbaa_vctx_record(TbaaVarCastCtx *vctx, Obj *var, Type *st) {
  if (!vctx || !var || !st || st->kind != TY_STRUCT || !st->members || st->size <= 0)
    return;
  uint64_t key = tbaa_struct_key(st);
  for (int i = 0; i < vctx->len; i++) {
    if (vctx->data[i].var == var) {
      if (vctx->data[i].first_key != key) {
        tbaa_mark_struct_unsafe(vctx->data[i].first_st);
        tbaa_mark_struct_unsafe(st);
      }
      return;
    }
  }
  if (vctx->len == vctx->cap) {
    int ncap = vctx->cap * 2;
    TbaaVarCastEntry *nb = malloc((size_t)ncap * sizeof(TbaaVarCastEntry));
    if (!nb)
      error("out of memory");
    memcpy(nb, vctx->data, (size_t)vctx->len * sizeof(TbaaVarCastEntry));
    if (vctx->data != vctx->inline_buf)
      free(vctx->data);
    vctx->data = nb;
    vctx->cap = ncap;
  }
  vctx->data[vctx->len].var = var;
  vctx->data[vctx->len].first_st = st;
  vctx->data[vctx->len].first_key = key;
  vctx->len++;
}

static void tbaa_mark_distinct_records(Type *r1, Type *r2) {
  if (!r1 || !r2)
    return;
  if (r1->kind == TY_UNION || r2->kind == TY_UNION) {
    if (r1->kind == TY_STRUCT)
      tbaa_mark_struct_unsafe(r1);
    if (r2->kind == TY_STRUCT)
      tbaa_mark_struct_unsafe(r2);
    return;
  }
  if (r1->members && r2->members && r1->size > 0 && r2->size > 0) {
    if (tbaa_struct_key(r1) != tbaa_struct_key(r2)) {
      tbaa_mark_struct_unsafe(r1);
      tbaa_mark_struct_unsafe(r2);
    }
  } else if (tbaa_canon_record(r1) != tbaa_canon_record(r2)) {
    tbaa_mark_struct_unsafe(r1);
    tbaa_mark_struct_unsafe(r2);
  }
}

static void tbaa_check_cast_src(Type *dst_rec, int dst_ptr_depth, Node *expr,
                                TbaaVarCastCtx *vctx, bool through_addr, int depth) {
  if (!dst_rec || !expr || depth > 16)
    return;
  int src_ptr_depth = 0;
  Type *src_rec = NULL;
  if (expr->ty) {
    src_rec = tbaa_unwrap_ptr_record_depth(expr->ty, &src_ptr_depth);
    if (src_rec)
      tbaa_mark_distinct_records(dst_rec, src_rec);
    if (through_addr && (expr->ty->kind == TY_STRUCT || expr->ty->kind == TY_UNION))
      tbaa_mark_distinct_records(dst_rec, expr->ty);
  }
  if (expr->kind == ND_CAST) {
    tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->m.lhs, vctx, false, depth + 1);
    return;
  }
  if (expr->kind == ND_COMMA || expr->kind == ND_CHAIN) {
    tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->m.rhs, vctx, through_addr, depth + 1);
    return;
  }
  if (expr->kind == ND_STMT_EXPR && expr->blk.result && expr->blk.result->m.lhs) {
    tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->blk.result->m.lhs, vctx, through_addr,
                        depth + 1);
    return;
  }
  if (expr->kind == ND_COND) {
    tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->ctrl.then, vctx, through_addr, depth + 1);
    tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->ctrl.els, vctx, through_addr, depth + 1);
    return;
  }
  if (expr->kind == ND_ADDR) {
    /* Taking &outer->in (struct Inner *) or &list->head (struct Node **) for a
     * destination of the exact same struct type and pointer depth is a normal
     * subobject/member-pointer reference, not a cross-struct cast or container_of.
     * Any casts inside `outer`/`list` are scanned independently by tbaa_scan_node. */
    if (!through_addr && src_rec && dst_rec->kind == TY_STRUCT &&
        src_rec->kind == TY_STRUCT && src_ptr_depth == dst_ptr_depth &&
        dst_rec->members && src_rec->members && dst_rec->size > 0 && src_rec->size > 0 &&
        tbaa_struct_key(dst_rec) == tbaa_struct_key(src_rec))
      return;
    tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->m.lhs, vctx, true, depth + 1);
    return;
  }
  if (expr->kind == ND_MEMBER && through_addr && expr->m.lhs) {
    tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->m.lhs, vctx, true, depth + 1);
    return;
  }
  if (expr->kind == ND_ADD || expr->kind == ND_SUB) {
    bool l_ptr = expr->m.lhs && expr->m.lhs->ty &&
                 (is_ptr(expr->m.lhs->ty) || is_array(expr->m.lhs->ty));
    bool r_ptr = expr->kind == ND_ADD && expr->m.rhs && expr->m.rhs->ty &&
                 (is_ptr(expr->m.rhs->ty) || is_array(expr->m.rhs->ty));
    if (l_ptr || r_ptr) {
      /* Pointer +/- integer offset: only trace the pointer base, never the index. */
      if (l_ptr)
        tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->m.lhs, vctx, false, depth + 1);
      if (r_ptr)
        tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->m.rhs, vctx, false, depth + 1);
    } else {
      /* Integer-only arithmetic (e.g., uintptr_t +/- offset): only trace ptr-sized ints. */
      int psz = pir_ptr_size();
      if (expr->m.lhs && expr->m.lhs->ty && is_integer(expr->m.lhs->ty) &&
          expr->m.lhs->ty->size >= psz)
        tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->m.lhs, vctx, false, depth + 1);
      if (expr->kind == ND_ADD && expr->m.rhs && expr->m.rhs->ty &&
          is_integer(expr->m.rhs->ty) && expr->m.rhs->ty->size >= psz)
        tbaa_check_cast_src(dst_rec, dst_ptr_depth, expr->m.rhs, vctx, false, depth + 1);
    }
    return;
  }
  if (expr->kind == ND_VAR && expr->m.var && !through_addr &&
      dst_rec->kind == TY_STRUCT && tbaa_is_generic_ptr_or_int(expr->m.var->ty)) {
    tbaa_vctx_record(vctx, expr->m.var, dst_rec);
  }
}

static Type *tbaa_find_src_struct_in_expr(Node *expr, int depth) {
  if (!expr || depth > 16)
    return NULL;
  if (expr->ty) {
    Type *r = tbaa_unwrap_ptr_record(expr->ty);
    if (r && r->kind == TY_STRUCT)
      return r;
  }
  if (expr->kind == ND_CAST)
    return tbaa_find_src_struct_in_expr(expr->m.lhs, depth + 1);
  if (expr->kind == ND_COMMA || expr->kind == ND_CHAIN)
    return tbaa_find_src_struct_in_expr(expr->m.rhs, depth + 1);
  if (expr->kind == ND_STMT_EXPR && expr->blk.result && expr->blk.result->m.lhs)
    return tbaa_find_src_struct_in_expr(expr->blk.result->m.lhs, depth + 1);
  if (expr->kind == ND_ADDR && expr->m.lhs) {
    if (expr->m.lhs->ty && expr->m.lhs->ty->kind == TY_STRUCT)
      return expr->m.lhs->ty;
    if (expr->m.lhs->kind == ND_MEMBER && expr->m.lhs->m.lhs &&
        expr->m.lhs->m.lhs->ty && expr->m.lhs->m.lhs->ty->kind == TY_STRUCT)
      return expr->m.lhs->m.lhs->ty;
  }
  if (expr->kind == ND_ADD || expr->kind == ND_SUB) {
    bool l_ptr = expr->m.lhs && expr->m.lhs->ty &&
                 (is_ptr(expr->m.lhs->ty) || is_array(expr->m.lhs->ty));
    bool r_ptr = expr->kind == ND_ADD && expr->m.rhs && expr->m.rhs->ty &&
                 (is_ptr(expr->m.rhs->ty) || is_array(expr->m.rhs->ty));
    if (l_ptr || r_ptr) {
      if (l_ptr) {
        Type *r = tbaa_find_src_struct_in_expr(expr->m.lhs, depth + 1);
        if (r)
          return r;
      }
      if (r_ptr)
        return tbaa_find_src_struct_in_expr(expr->m.rhs, depth + 1);
      return NULL;
    }
    Type *r = tbaa_find_src_struct_in_expr(expr->m.lhs, depth + 1);
    if (r)
      return r;
    if (expr->kind == ND_ADD)
      return tbaa_find_src_struct_in_expr(expr->m.rhs, depth + 1);
  }
  return NULL;
}

static void tbaa_scan_node(Node *n, TbaaVarCastCtx *vctx, int depth) {
  if (!n || depth > 512)
    return;
  if (n->ty)
    tbaa_scan_type(n->ty, 0);

  switch (n->kind) {
  case ND_NULL_STMT:
  case ND_NULL_EXPR:
  case ND_NUM:
  case ND_BREAK:
  case ND_CONT:
  case ND_GOTO:
  case ND_CASE:
  case ND_DEFAULT:
  case ND_LABEL:
  case ND_THREAD_FENCE:
  case ND_UNREACHABLE:
  case ND_TRAP:
  case ND_UNKNOWN:
    return;

  case ND_VAR:
    if (n->m.var)
      tbaa_scan_type(n->m.var->ty, 0);
    return;

  case ND_CAST: {
    int dst_depth = 0;
    Type *dst_rec = tbaa_unwrap_ptr_record_depth(n->ty, &dst_depth);
    if (dst_rec)
      tbaa_check_cast_src(dst_rec, dst_depth, n->m.lhs, vctx, false, 0);
    tbaa_scan_node(n->m.lhs, vctx, depth + 1);
    return;
  }

  case ND_ASSIGN: {
    if (n->m.lhs && n->m.rhs) {
      int dst_depth = 0;
      Type *dst_rec = tbaa_unwrap_ptr_record_depth(n->m.lhs->ty, &dst_depth);
      if (dst_rec) {
        tbaa_check_cast_src(dst_rec, dst_depth, n->m.rhs, vctx, false, 0);
      } else if (n->m.lhs->kind == ND_VAR && n->m.lhs->m.var &&
                 tbaa_is_generic_ptr_or_int(n->m.lhs->m.var->ty)) {
        Type *src_st = tbaa_find_src_struct_in_expr(n->m.rhs, 0);
        if (src_st)
          tbaa_vctx_record(vctx, n->m.lhs->m.var, src_st);
      }
    }
    tbaa_scan_node(n->m.lhs, vctx, depth + 1);
    tbaa_scan_node(n->m.rhs, vctx, depth + 1);
    return;
  }

  case ND_ALLOCA:
  case ND_ALLOCA_ZINIT:
    if (n->m.var)
      tbaa_scan_type(n->m.var->ty, 0);
    tbaa_scan_node(n->m.lhs, vctx, depth + 1);
    return;

  case ND_MEMBER:
  case ND_POS:
  case ND_NEG:
  case ND_ADDR:
  case ND_DEREF:
  case ND_NOT:
  case ND_BITNOT:
  case ND_EXPR_STMT:
  case ND_RETURN:
  case ND_VA_START:
  case ND_VA_ARG:
  case ND_CLZ:
  case ND_CTZ:
  case ND_POPCNT:
  case ND_BSWAP:
  case ND_BITREV:
  case ND_ABS:
  case ND_FABS:
  case ND_FSQRT:
  case ND_FLOOR:
  case ND_CEIL:
  case ND_FTRUNC:
  case ND_ROUND:
  case ND_REAL:
  case ND_IMAG:
    tbaa_scan_node(n->m.lhs, vctx, depth + 1);
    return;

  case ND_ADD:
  case ND_SUB:
  case ND_MUL:
  case ND_DIV:
  case ND_REM:
  case ND_BITAND:
  case ND_BITOR:
  case ND_BITXOR:
  case ND_SHL:
  case ND_SHR:
  case ND_SAR:
  case ND_EQ:
  case ND_NE:
  case ND_LT:
  case ND_LE:
  case ND_GT:
  case ND_GE:
  case ND_COMMA:
  case ND_CHAIN:
  case ND_LOGAND:
  case ND_LOGOR:
  case ND_ARITH_ASSIGN:
  case ND_POST_INCDEC:
  case ND_ATOMIC_RMW:
  case ND_EXCH:
  case ND_VA_COPY:
  case ND_ROTL:
  case ND_ROTR:
  case ND_FMIN:
  case ND_FMAX:
  case ND_COPYSIGN:
  case ND_COMPLEX:
    tbaa_scan_node(n->m.lhs, vctx, depth + 1);
    tbaa_scan_node(n->m.rhs, vctx, depth + 1);
    return;

  case ND_FMA:
  case ND_CKD_ARITH:
    tbaa_scan_node(n->m.lhs, vctx, depth + 1);
    tbaa_scan_node(n->m.rhs, vctx, depth + 1);
    tbaa_scan_node(n->m.target, vctx, depth + 1);
    return;

  case ND_INIT_SEQ:
    if (n->m.var)
      tbaa_scan_type(n->m.var->ty, 0);
    for (Node *c = n->m.lhs; c; c = c->next)
      tbaa_scan_node(c, vctx, depth + 1);
    return;

  case ND_BLOCK:
  case ND_STMT_EXPR:
    for (Node *c = n->blk.body; c; c = c->next)
      tbaa_scan_node(c, vctx, depth + 1);
    return;

  case ND_IF:
  case ND_COND:
    tbaa_scan_node(n->ctrl.cond, vctx, depth + 1);
    tbaa_scan_node(n->ctrl.then, vctx, depth + 1);
    tbaa_scan_node(n->ctrl.els, vctx, depth + 1);
    return;

  case ND_FOR:
    tbaa_scan_node(n->ctrl.for_init, vctx, depth + 1);
    tbaa_scan_node(n->ctrl.cond, vctx, depth + 1);
    tbaa_scan_node(n->ctrl.then, vctx, depth + 1);
    tbaa_scan_node(n->ctrl.for_inc, vctx, depth + 1);
    return;

  case ND_DO:
    tbaa_scan_node(n->ctrl.then, vctx, depth + 1);
    tbaa_scan_node(n->ctrl.cond, vctx, depth + 1);
    return;

  case ND_SWITCH:
    tbaa_scan_node(n->ctrl.cond, vctx, depth + 1);
    tbaa_scan_node(n->ctrl.then, vctx, depth + 1);
    return;

  case ND_FUNCALL:
    tbaa_scan_node(n->call.expr, vctx, depth + 1);
    if (n->call.rtn_buf)
      tbaa_scan_type(n->call.rtn_buf->ty, 0);
    for (Obj *a = n->call.args; a; a = a->param_next) {
      tbaa_scan_type(a->ty, 0);
      if (a->arg_expr) {
        int dst_depth = 0;
        Type *dst_rec = tbaa_unwrap_ptr_record_depth(a->ty, &dst_depth);
        if (dst_rec)
          tbaa_check_cast_src(dst_rec, dst_depth, a->arg_expr, vctx, false, 0);
        tbaa_scan_node(a->arg_expr, vctx, depth + 1);
      }
    }
    return;

  case ND_CAS:
    tbaa_scan_node(n->cas.addr, vctx, depth + 1);
    tbaa_scan_node(n->cas.old_val, vctx, depth + 1);
    tbaa_scan_node(n->cas.new_val, vctx, depth + 1);
    return;
  }
}

static void tbaa_scan_scope_tags(Scope *sc) {
  if (!sc || !sc->tags.buckets || sc->tags.capacity <= 0)
    return;
  for (int i = 0; i < sc->tags.capacity; i++) {
    HashEntry *e = &sc->tags.buckets[i];
    if (e->key && e->key != TOMBSTONE && e->val)
      tbaa_scan_type((Type *)e->val, 0);
  }
}

static void tbaa_scan_scope_locals(Scope *sc, int depth) {
  if (!sc || depth > 256)
    return;
  tbaa_scan_scope_tags(sc);
  for (Obj *v = sc->locals; v; v = v->next)
    tbaa_scan_type(v->ty, 0);
  for (Scope *ch = sc->children; ch; ch = ch->sibling_next)
    tbaa_scan_scope_locals(ch, depth + 1);
}

static void tbaa_prescan_func(Obj *fn) {
  if (!fn || !fn->ty || opt_pir_opt_level < 2)
    return;
  if (tbaa_pending_unsafe_len > 0)
    tbaa_drain_pending_unsafe();
  Scope *sc = fn->ty->scopes;
  while (sc && sc->parent)
    sc = sc->parent;
  if (sc) {
    tbaa_file_scope = sc;
    tbaa_scan_scope_tags(sc);
  }
  tbaa_scan_type(fn->ty, 0);
  tbaa_scan_scope_locals(fn->ty->scopes, 0);
  for (Obj *sv = fn->static_lvars; sv; sv = sv->next)
    tbaa_scan_type(sv->ty, 0);

  TbaaVarCastCtx vctx;
  tbaa_vctx_init(&vctx);
  tbaa_scan_node(fn->body, &vctx, 0);
  tbaa_vctx_free(&vctx);
}

static uint8_t pir_tbaa_struct_bucket_if_safe(Type *st) {
  if (!st || st->kind != TY_STRUCT || !st->members || st->size <= 0)
    return 0u;
  if ((st->qual & (Q_VOLATILE | Q_ATOMIC)) != 0)
    return 0u;
  Type *cst = tbaa_canon_struct(st);
  if (!cst || cst->kind != TY_STRUCT || !cst->members || cst->size <= 0)
    return 0u;
  if (tbaa_pending_unsafe_len > 0)
    tbaa_drain_pending_unsafe();
  tbaa_scan_type(cst, 0);
  uint64_t key = tbaa_struct_key(cst);
  if (tbaa_unsafe_contains(key))
    return 0u;
  return tbaa_bucket_for_key(key);
}

static void tbaa_fwrite_patched(FILE *out, const char *buf, size_t len, uint32_t bad_buckets) {
  const char needle[] = ", tbaa ";
  const size_t nlen = sizeof(needle) - 1;
  size_t pos = 0;
  while (pos < len) {
    size_t i = pos;
    bool found = false;
    while (i + nlen < len) {
      if (buf[i] == ',' && memcmp(buf + i, needle, nlen) == 0) {
        size_t d = i + nlen;
        unsigned val = 0;
        size_t digits = 0;
        while (d < len && buf[d] >= '0' && buf[d] <= '9' && digits < 4) {
          val = val * 10u + (unsigned)(buf[d] - '0');
          d++;
          digits++;
        }
        if (digits > 0 && d < len && buf[d] == '\n' && val >= 8u && val <= 255u) {
          unsigned bucket = val >> 3u;
          if ((bad_buckets & (1u << bucket)) != 0u) {
            unsigned sc = val & 7u;
            if (sc != 0u) {
              fwrite(buf + pos, 1, (i + nlen) - pos, out);
              fputc((int)('0' + sc), out);
            } else {
              fwrite(buf + pos, 1, i - pos, out);
            }
            pos = d;
            found = true;
            break;
          }
        }
      }
      i++;
    }
    if (!found) {
      fwrite(buf + pos, 1, len - pos, out);
      break;
    }
  }
}

static uint8_t pir_tbaa_tag_for_type(Type *ty, bool is_union_or_char_ctx) {
  if (!ty || is_union_or_char_ctx || opt_pir_opt_level < 2)
    return 0u;
  if ((ty->qual & (Q_VOLATILE | Q_ATOMIC)) != 0)
    return 0u;
  switch (ty->kind) {
  case TY_SHORT:
  case TY_INT:
  case TY_LONG:
  case TY_LONGLONG:
    if (ty->size == 2) return 1u;
    if (ty->size == 4) return 2u;
    if (ty->size == 8) return 3u;
    return 0u;
  case TY_FLOAT:
    return (ty->size == 4) ? 4u : 0u;
  case TY_DOUBLE:
    return (ty->size == 8) ? 5u : 0u;
  case TY_PTR:
  case TY_NULLPTR:
    return 6u;
  case TY_VOID:
  case TY_BOOL:
  case TY_PCHAR:
  case TY_CHAR:
  case TY_INT128:
  case TY_LDOUBLE:
  case TY_CFLOAT:
  case TY_CDOUBLE:
  case TY_CLDOUBLE:
  case TY_ENUM_INCMP:
  case TY_FUNC:
  case TY_FUNC_INCMP:
  case TY_ARRAY:
  case TY_ARRAY_INCMP:
  case TY_VLA:
  case TY_STRUCT:
  case TY_UNION:
  case TY_BITINT:
  case TY_AUTO:
    return 0u;
  }
  return 0u;
}

static uint8_t pir_tbaa_tag_for_lval(Node *node) {
  if (!node || !node->ty)
    return 0u;
  uint8_t scalar_cls = pir_tbaa_tag_for_type(node->ty, node_has_union_access(node));
  if (scalar_cls == 0u)
    return 0u;
  if (node->kind == ND_MEMBER && node->m.lhs && node->m.lhs->ty &&
      node->m.lhs->ty->kind == TY_STRUCT && node->m.member &&
      !node->m.member->is_bitfield &&
      (node->m.lhs->ty->qual & (Q_VOLATILE | Q_ATOMIC)) == 0) {
    uint8_t bucket = pir_tbaa_struct_bucket_if_safe(node->m.lhs->ty);
    if (bucket != 0u) {
      if (fc)
        fc->tbaa_used_buckets |= (1u << bucket);
      return (uint8_t)((bucket << 3u) | scalar_cls);
    }
  }
  return scalar_cls;
}

static PirVal emit_load_scalar_ex(PirVal addr, Type *ty, int32_t align_hint,
                                  uint8_t order, bool known_aligned, uint8_t tbaa) {
  ensure_open_block();
  const char *pt = pir_scalar_ty_name(ty);
  int r;
  if (ty->qual & Q_ATOMIC) {
    int64_t sz = ty->size > 0 ? ty->size : (pir_ty_bits(pt) / 8);
    r = emit_atomic_scalar_op(AT_LOAD, addr, -1, pt, sz, order, known_aligned);
  } else {
    int32_t p2 = align_floor_pow2(align_hint > 0 ? align_hint : pir_scalar_align(ty));
    r = new_tid();
    if (tbaa != 0u && !(ty->qual & Q_VOLATILE))
      sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d, tbaa %u\n",
                r, pt, addr.id, p2, (unsigned)tbaa);
    else
      sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d%s\n",
                r, pt, addr.id, p2, (ty->qual & Q_VOLATILE) ? " [volatile]" : "");
  }
  PirVal res = {r, pt};
  return emit_bitint_norm(res, ty);
}

static void emit_store_scalar_ex(PirVal val, PirVal addr, Type *ty, int32_t align_hint,
                                 uint8_t order, bool known_aligned, uint8_t tbaa) {
  ensure_open_block();
  const char *pt = pir_scalar_ty_name(ty);
  if (ty->qual & Q_ATOMIC) {
    int64_t sz = ty->size > 0 ? ty->size : (pir_ty_bits(pt) / 8);
    emit_atomic_scalar_op(AT_STORE, addr, val.id, pt, sz, order, known_aligned);
  } else {
    int32_t p2 = align_floor_pow2(align_hint > 0 ? align_hint : pir_scalar_align(ty));
    if (tbaa != 0u && !(ty->qual & Q_VOLATILE))
      sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %d, tbaa %u\n",
                pt, val.id, addr.id, p2, (unsigned)tbaa);
    else
      sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %d%s\n",
                pt, val.id, addr.id, p2, (ty->qual & Q_VOLATILE) ? " [volatile]" : "");
  }
}

static void emit_store_scalar(PirVal val, PirVal addr, Type *ty, int32_t align_hint) {
  emit_store_scalar_ex(val, addr, ty, align_hint, 5, false, 0u);
}

static PirVal emit_ptr_add_imm(PirVal base, int64_t off) {
  if (off == 0)
    return base;
  ensure_open_block();
  int r = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = ptr_add.%s %%t%d, %" PRIi64 " [inbounds]\n",
            r, pir_ptr_int_ty(), base.id, off);
  PirVal res = {r, "ptr"};
  return res;
}

/* =========================================================================
 * 8. Bitfield Load / Store Lowering (Aligned & Unaligned)
 * ========================================================================= */

static int emit_load_bytes(PirVal addr, int32_t count, const char *vsuf, bool big_endian) {
  int acc = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = const.i64 0\n", acc);
  for (int32_t i = 0; i < count; i++) {
    PirVal bp = emit_ptr_add_imm(addr, i);
    int b = new_tid();
    int b64 = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = load.i8 %%t%d, align 1%s\n", b, bp.id, vsuf);
    sb_printf(&fc->body_sb, "    %%t%d = zext.i64 %%t%d\n", b64, b);
    int shift = (big_endian ? (count - 1 - i) : i) * 8;
    int sh = b64;
    if (shift > 0) {
      sh = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = shl.i64 %%t%d, %d\n", sh, b64, shift);
    }
    int nacc = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = or.i64 %%t%d, %%t%d\n", nacc, acc, sh);
    acc = nacc;
  }
  return acc;
}

static void emit_store_bytes(PirVal addr, int val64, int32_t count, const char *vsuf, bool big_endian) {
  for (int32_t i = 0; i < count; i++) {
    PirVal bp = emit_ptr_add_imm(addr, i);
    int shift = (big_endian ? (count - 1 - i) : i) * 8;
    int src = val64;
    if (shift > 0) {
      src = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = shr.i64 %%t%d, %d\n", src, val64, shift);
    }
    int b8 = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = trunc.i8 %%t%d\n", b8, src);
    sb_printf(&fc->body_sb, "    store.i8 %%t%d, %%t%d, align 1%s\n", b8, bp.id, vsuf);
  }
}

static PirVal emit_bitfield_result(int val64, Member *mem) {
  int ret64 = val64;
  if (mem->bit_width > 0 && mem->bit_width < 64) {
    bool is_u = mem->ty->is_unsigned || mem->ty->kind == TY_BOOL;
    if (is_u) {
      uint64_t mask = (UINT64_C(1) << mem->bit_width) - UINT64_C(1);
      int m = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = and.i64 %%t%d, %" PRIu64 "\n", m, val64, mask);
      ret64 = m;
    } else {
      int sh = 64 - mem->bit_width;
      int s1 = new_tid();
      int s2 = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = shl.i64 %%t%d, %d\n", s1, val64, sh);
      sb_printf(&fc->body_sb, "    %%t%d = sar.i64 %%t%d, %d\n", s2, s1, sh);
      ret64 = s2;
    }
  }
  const char *dst_t = pir_scalar_ty_name(mem->ty);
  if (!strcmp(dst_t, "i64")) {
    PirVal res = {ret64, "i64"};
    return res;
  }
  int tr = new_tid();
  if (pir_ty_bits(dst_t) > 64) {
    bool is_u = mem->ty->is_unsigned || mem->ty->kind == TY_BOOL;
    sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d\n", tr, is_u ? "zext" : "sext", dst_t, ret64);
  } else {
    sb_printf(&fc->body_sb, "    %%t%d = trunc.%s %%t%d\n", tr, dst_t, ret64);
  }
  PirVal res = {tr, dst_t};
  return res;
}

static bool span_overlaps_other_loc(Type *sty, Member *target, int64_t off, int32_t sz) {
  if (!sty || sty->kind != TY_STRUCT)
    return true;
  /* Identify the maximal contiguous nonzero-width bitfield run containing target
   * (ISO C11/C17 §3.14p3 memory location). Any member outside that run, or any
   * other volatile bitfield, must not overlap [off, off + sz). */
  Member *run_start = NULL, *run_end = NULL, *cur_start = NULL;
  for (Member *m = sty->members; m; m = m->next) {
    bool nz_bf = m->is_bitfield && m->bit_width > 0;
    if (nz_bf) {
      if (!cur_start)
        cur_start = m;
      if (m == target)
        run_start = cur_start;
    } else {
      if (run_start && !run_end)
        run_end = m;
      cur_start = NULL;
    }
  }
  if (!run_start)
    return true;
  bool in_run = false;
  for (Member *m = sty->members; m; m = m->next) {
    if (m == run_start)
      in_run = true;
    if (m == run_end)
      in_run = false;
    if (m == target)
      continue;
    if (in_run && !(m->ty->qual & Q_VOLATILE))
      continue;
    int64_t m_lo, m_hi;
    if (m->is_bitfield) {
      if (m->bit_width <= 0)
        continue;
      m_lo = m->offset + m->bit_offset / 8;
      m_hi = m->offset + (m->bit_offset + m->bit_width + 7) / 8;
    } else {
      if (m->ty->size <= 0)
        continue;
      m_lo = m->offset;
      m_hi = m->offset + m->ty->size;
    }
    if (m_lo < off + sz && m_hi > off)
      return true;
  }
  return false;
}

/* Try selecting a single naturally aligned 1/2/4/8-byte word for a non-volatile,
 * non-packed bitfield access without touching any separate C11/C17 §3.14p3
 * memory location or volatile member, and without crossing struct bounds. */
static bool pick_aligned_bf_unit(Node *bf_node, Member *mem, int32_t base_al,
                                 int32_t *out_unit_sz, int64_t *out_delta, int *out_shift) {
  if (!bf_node || !bf_node->m.lhs || !bf_node->m.lhs->ty || mem->is_packed)
    return false;
  Type *sty = bf_node->m.lhs->ty;
  if (sty->kind != TY_STRUCT || sty->size <= 0)
    return false;
  int32_t byte_skip = mem->bit_offset / 8;
  int32_t eff_off = mem->bit_offset % 8;
  int32_t fp = (eff_off + mem->bit_width + 7) / 8;
  if (fp > 8)
    return false;
  int64_t abs_byte = mem->offset + byte_skip;
  static const int32_t sizes[4] = {1, 2, 4, 8};
  for (int i = 0; i < 4; i++) {
    int32_t usz = sizes[i];
    if (usz < fp || usz > base_al)
      continue;
    int64_t aligned_off = abs_byte & ~((int64_t)usz - 1);
    int64_t byte_in_word = abs_byte - aligned_off;
    if (aligned_off < 0 || byte_in_word + fp > usz || aligned_off + usz > sty->size)
      continue;
    if (usz > fp && span_overlaps_other_loc(sty, mem, aligned_off, usz))
      continue;
    *out_unit_sz = usz;
    *out_delta = aligned_off - mem->offset;
    if (pir_tinfo.is_big_endian)
      *out_shift = usz * 8 - (int)(byte_in_word * 8 + eff_off) - mem->bit_width;
    else
      *out_shift = (int)(byte_in_word * 8 + eff_off);
    return true;
  }
  return false;
}

static PirVal emit_bitfield_load(PirVal addr, Member *mem, bool is_vol, Node *bf_node, int32_t base_al) {
  if (is_bitint_mem(mem->ty) || mem->bit_width > 64)
    error("wide _BitInt(>64) bit-field is not yet supported in PIR backend");
  ensure_open_block();

  int32_t unit_sz = 0;
  int64_t delta = 0;
  int shift = 0;
  if (!is_vol && pick_aligned_bf_unit(bf_node, mem, base_al, &unit_sz, &delta, &shift)) {
    const char *ut = (unit_sz == 8) ? "i64" : (unit_sz == 4) ? "i32" : (unit_sz == 2) ? "i16" : "i8";
    PirVal wp = emit_ptr_add_imm(addr, delta);
    int raw = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d\n", raw, ut, wp.id, unit_sz);
    int w64 = raw;
    if (unit_sz < 8) {
      w64 = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = zext.i64 %%t%d\n", w64, raw);
    }
    if (shift > 0) {
      int s = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = shr.i64 %%t%d, %d\n", s, w64, shift);
      w64 = s;
    }
    return emit_bitfield_result(w64, mem);
  }

  const char *vsuf = is_vol ? " [volatile]" : "";
  int32_t byte_skip = mem->bit_offset / 8;
  int32_t eff_off = mem->bit_offset % 8;
  int32_t fp = (eff_off + mem->bit_width + 7) / 8;
  addr = emit_ptr_add_imm(addr, byte_skip);

  if (pir_tinfo.is_big_endian) {
    int32_t trail = fp * 8 - eff_off - mem->bit_width;
    int acc;
    if (fp <= 8) {
      acc = emit_load_bytes(addr, fp, vsuf, true);
      if (trail > 0) {
        int s = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = shr.i64 %%t%d, %d\n", s, acc, trail);
        acc = s;
      }
    } else {
      PirVal lo_addr = emit_ptr_add_imm(addr, 1);
      int lo64 = emit_load_bytes(lo_addr, 8, vsuf, true);
      int lo_part = lo64;
      if (trail > 0) {
        lo_part = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = shr.i64 %%t%d, %d\n", lo_part, lo64, trail);
      }
      int b0 = new_tid();
      int b0_64 = new_tid();
      int hi_part = new_tid();
      int nacc = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = load.i8 %%t%d, align 1%s\n", b0, addr.id, vsuf);
      sb_printf(&fc->body_sb, "    %%t%d = zext.i64 %%t%d\n", b0_64, b0);
      sb_printf(&fc->body_sb, "    %%t%d = shl.i64 %%t%d, %d\n", hi_part, b0_64, 64 - trail);
      sb_printf(&fc->body_sb, "    %%t%d = or.i64 %%t%d, %%t%d\n", nacc, lo_part, hi_part);
      acc = nacc;
    }
    return emit_bitfield_result(acc, mem);
  }

  int32_t lo_bytes = fp > 8 ? 8 : fp;
  int acc = emit_load_bytes(addr, lo_bytes, vsuf, false);

  /* Shift out eff_off, merge 9th byte if bitfield crosses 64-bit boundary */
  if (eff_off > 0) {
    int s = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = shr.i64 %%t%d, %d\n", s, acc, eff_off);
    acc = s;
  }
  if (fp > 8) {
    PirVal bp8 = emit_ptr_add_imm(addr, 8);
    int b = new_tid();
    int b64 = new_tid();
    int sh = new_tid();
    int nacc = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = load.i8 %%t%d, align 1%s\n", b, bp8.id, vsuf);
    sb_printf(&fc->body_sb, "    %%t%d = zext.i64 %%t%d\n", b64, b);
    sb_printf(&fc->body_sb, "    %%t%d = shl.i64 %%t%d, %d\n", sh, b64, 64 - eff_off);
    sb_printf(&fc->body_sb, "    %%t%d = or.i64 %%t%d, %%t%d\n", nacc, acc, sh);
    acc = nacc;
  }
  return emit_bitfield_result(acc, mem);
}

static PirVal emit_bitfield_store(PirVal val, PirVal addr, Member *mem, bool is_vol, Node *bf_node, int32_t base_al) {
  if (is_bitint_mem(mem->ty) || mem->bit_width > 64)
    error("wide _BitInt(>64) bit-field is not yet supported in PIR backend");
  ensure_open_block();
  const char *vsuf = is_vol ? " [volatile]" : "";
  /* Convert val to i64 */
  int v64 = val.id;
  if (strcmp(val.ty, "i64") != 0) {
    v64 = new_tid();
    if (pir_ty_bits(val.ty) > 64)
      sb_printf(&fc->body_sb, "    %%t%d = trunc.i64 %%t%d\n", v64, val.id);
    else
      sb_printf(&fc->body_sb, "    %%t%d = zext.i64 %%t%d\n", v64, val.id);
  }
  if (mem->ty->kind == TY_BOOL) {
    int nb = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = cmp_ne.i64 %%t%d, 0\n", nb, v64);
    v64 = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = zext.i64 %%t%d\n", v64, nb);
  }

  uint64_t val_mask = (mem->bit_width >= 64) ? ~UINT64_C(0) : ((UINT64_C(1) << mem->bit_width) - 1);

  int32_t unit_sz = 0;
  int64_t delta = 0;
  int shift = 0;
  if (!is_vol && pick_aligned_bf_unit(bf_node, mem, base_al, &unit_sz, &delta, &shift)) {
    const char *ut = (unit_sz == 8) ? "i64" : (unit_sz == 4) ? "i32" : (unit_sz == 2) ? "i16" : "i8";
    PirVal wp = emit_ptr_add_imm(addr, delta);
    int merged;
    if (shift == 0 && mem->bit_width == unit_sz * 8) {
      merged = v64;
    } else {
      int raw = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d\n", raw, ut, wp.id, unit_sz);
      int old64 = raw;
      if (unit_sz < 8) {
        old64 = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = zext.i64 %%t%d\n", old64, raw);
      }
      uint64_t clear_mask = ~(val_mask << shift);
      int cleared = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = and.i64 %%t%d, 0x%" PRIx64 "\n", cleared, old64, clear_mask);
      int masked = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = and.i64 %%t%d, 0x%" PRIx64 "\n", masked, v64, val_mask);
      int shifted = masked;
      if (shift > 0) {
        shifted = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = shl.i64 %%t%d, %d\n", shifted, masked, shift);
      }
      merged = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = or.i64 %%t%d, %%t%d\n", merged, cleared, shifted);
    }
    int st_v = merged;
    if (unit_sz < 8) {
      st_v = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = trunc.%s %%t%d\n", st_v, ut, merged);
    }
    sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %d\n", ut, st_v, wp.id, unit_sz);
    return emit_bitfield_result(v64, mem);
  }

  int32_t byte_skip = mem->bit_offset / 8;
  int32_t eff_off = mem->bit_offset % 8;
  int32_t fp = (eff_off + mem->bit_width + 7) / 8;
  addr = emit_ptr_add_imm(addr, byte_skip);

  if (pir_tinfo.is_big_endian) {
    int32_t trail = fp * 8 - eff_off - mem->bit_width;
    if (fp <= 8) {
      int merged;
      if (eff_off == 0 && (mem->bit_width % 8) == 0) {
        merged = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = and.i64 %%t%d, 0x%" PRIx64 "\n", merged, v64, val_mask);
      } else {
        int old = emit_load_bytes(addr, fp, vsuf, true);
        uint64_t field_mask = val_mask << trail;
        uint64_t clear_mask = ~field_mask;
        int cleared = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = and.i64 %%t%d, 0x%" PRIx64 "\n", cleared, old, clear_mask);
        int masked = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = and.i64 %%t%d, 0x%" PRIx64 "\n", masked, v64, val_mask);
        int shifted = masked;
        if (trail > 0) {
          shifted = new_tid();
          sb_printf(&fc->body_sb, "    %%t%d = shl.i64 %%t%d, %d\n", shifted, masked, trail);
        }
        merged = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = or.i64 %%t%d, %%t%d\n", merged, cleared, shifted);
      }
      emit_store_bytes(addr, merged, fp, vsuf, true);
    } else {
      /* 9-byte BE bitfield: bottom (8 - eff_off) bits of byte 0 + top (64 - trail) bits of bytes 1..8 */
      int hi_bits = 8 - eff_off;
      uint32_t hi_mask = (1u << hi_bits) - 1u;
      int ob0 = new_tid();
      int cb0 = new_tid();
      int vhi = new_tid();
      int vhi8 = new_tid();
      int mhi8 = new_tid();
      int nb0 = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = load.i8 %%t%d, align 1%s\n", ob0, addr.id, vsuf);
      sb_printf(&fc->body_sb, "    %%t%d = and.i8 %%t%d, 0x%x\n", cb0, ob0, (~hi_mask) & 0xffu);
      sb_printf(&fc->body_sb, "    %%t%d = shr.i64 %%t%d, %d\n", vhi, v64, 64 - trail);
      sb_printf(&fc->body_sb, "    %%t%d = trunc.i8 %%t%d\n", vhi8, vhi);
      sb_printf(&fc->body_sb, "    %%t%d = and.i8 %%t%d, 0x%x\n", mhi8, vhi8, hi_mask & 0xffu);
      sb_printf(&fc->body_sb, "    %%t%d = or.i8 %%t%d, %%t%d\n", nb0, cb0, mhi8);
      sb_printf(&fc->body_sb, "    store.i8 %%t%d, %%t%d, align 1%s\n", nb0, addr.id, vsuf);

      PirVal lo_addr = emit_ptr_add_imm(addr, 1);
      int old_lo = emit_load_bytes(lo_addr, 8, vsuf, true);
      uint64_t keep_mask = (UINT64_C(1) << trail) - 1;
      int clo = new_tid();
      int vlo = new_tid();
      int mlo = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = and.i64 %%t%d, 0x%" PRIx64 "\n", clo, old_lo, keep_mask);
      sb_printf(&fc->body_sb, "    %%t%d = shl.i64 %%t%d, %d\n", vlo, v64, trail);
      sb_printf(&fc->body_sb, "    %%t%d = or.i64 %%t%d, %%t%d\n", mlo, clo, vlo);
      emit_store_bytes(lo_addr, mlo, 8, vsuf, true);
    }
    return emit_bitfield_result(v64, mem);
  }

  int32_t lo_bytes = fp > 8 ? 8 : fp;
  int merged;
  if (eff_off == 0 && (mem->bit_width % 8) == 0) {
    /* Byte-aligned whole-byte bit-field: overwrites all touched bytes without RMW. */
    merged = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = and.i64 %%t%d, 0x%" PRIx64 "\n", merged, v64, val_mask);
  } else {
    /* Read current low bytes (0..lo_bytes-1) into i64 */
    int old = emit_load_bytes(addr, lo_bytes, vsuf, false);

    uint64_t field_mask = val_mask << eff_off;
    uint64_t clear_mask = ~field_mask;

    int cleared = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = and.i64 %%t%d, 0x%" PRIx64 "\n", cleared, old, clear_mask);
    int masked = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = and.i64 %%t%d, 0x%" PRIx64 "\n", masked, v64, val_mask);
    int shifted = masked;
    if (eff_off > 0) {
      shifted = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = shl.i64 %%t%d, %d\n",
                shifted, masked, eff_off);
    }
    merged = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = or.i64 %%t%d, %%t%d\n", merged, cleared, shifted);
  }

  /* Store `lo_bytes` bytes back */
  emit_store_bytes(addr, merged, lo_bytes, vsuf, false);

  /* If bitfield spans into 9th byte, update byte 8 */
  if (fp > 8) {
    int hi_bits = eff_off + mem->bit_width - 64;
    uint32_t hi_mask = (1u << hi_bits) - 1u;
    PirVal bp8 = emit_ptr_add_imm(addr, 8);
    int ob8 = new_tid();
    int cb8 = new_tid();
    int vhi = new_tid();
    int vhi8 = new_tid();
    int mhi8 = new_tid();
    int nb8 = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = load.i8 %%t%d, align 1%s\n", ob8, bp8.id, vsuf);
    sb_printf(&fc->body_sb, "    %%t%d = and.i8 %%t%d, 0x%x\n", cb8, ob8, (~hi_mask) & 0xffu);
    sb_printf(&fc->body_sb, "    %%t%d = shr.i64 %%t%d, %d\n", vhi, v64, 64 - eff_off);
    sb_printf(&fc->body_sb, "    %%t%d = trunc.i8 %%t%d\n", vhi8, vhi);
    sb_printf(&fc->body_sb, "    %%t%d = and.i8 %%t%d, 0x%x\n", mhi8, vhi8, hi_mask & 0xffu);
    sb_printf(&fc->body_sb, "    %%t%d = or.i8 %%t%d, %%t%d\n", nb8, cb8, mhi8);
    sb_printf(&fc->body_sb, "    store.i8 %%t%d, %%t%d, align 1%s\n", nb8, bp8.id, vsuf);
  }

  /* Return bitfield-truncated value (signed or unsigned per mem->ty) */
  return emit_bitfield_result(v64, mem);
}

static const char *atomic_int_ty_for_size(int64_t sz) {
  switch (sz) {
  case 1: return "i8";
  case 2: return "i16";
  case 4: return "i32";
  case 8: return "i64";
  default: return NULL;
  }
}

static int32_t effective_ptr_target_align(Node *ptr_expr, int32_t fallback_al);

static int32_t min_align_p2(int32_t a, int32_t b) {
  return align_floor_pow2(a < b ? a : b);
}

static int32_t cap_align_by_offset(int32_t a, uint64_t u) {
  if (u != 0u) {
    uint64_t low = u & (UINT64_C(0) - u);
    if (low < (uint64_t)a)
      a = (int32_t)low;
  }
  return a;
}

static int32_t effective_lval_align(Node *n) {
  if (!n || !n->ty)
    return 1;
  int32_t al = n->ty->align > 0 ? n->ty->align : 1;
  switch (n->kind) {
  case ND_VAR:
    if (n->m.var && n->m.var->alt_align > 0 && n->m.var->alt_align < al)
      al = n->m.var->alt_align;
    return align_floor_pow2(al);
  case ND_MEMBER: {
    Member *m = n->m.member;
    if (m->is_packed)
      return 1;
    int32_t base_al = effective_lval_align(n->m.lhs);
    return align_floor_pow2(cap_align_by_offset(base_al < al ? base_al : al, (uint64_t)m->offset));
  }
  case ND_DEREF:
    return effective_ptr_target_align(n->m.lhs, al);
  case ND_COND:
    return min_align_p2(al, min_align_p2(effective_lval_align(n->ctrl.then),
                                         effective_lval_align(n->ctrl.els)));
  case ND_COMMA:
  case ND_CHAIN:
    return effective_lval_align(n->m.rhs);
  case ND_ASSIGN: {
    Node *l = n->m.lhs;
    if (l && l->ty && (is_mem_val_ty(l->ty) || l->ty->kind == TY_ARRAY) &&
        ((l->ty->qual & Q_ATOMIC) || (get_elem(l->ty)->qual & Q_VOLATILE)))
      return effective_lval_align(n->m.rhs);
    return effective_lval_align(l);
  }
  case ND_CAST:
    if (is_mem_val_ty(n->ty) || is_array(n->ty))
      return effective_lval_align(n->m.lhs);
    return align_floor_pow2(al);
  default:
    return align_floor_pow2(al);
  }
}

static int32_t effective_ptr_target_align(Node *ptr_expr, int32_t fallback_al) {
  int32_t fb = align_floor_pow2(fallback_al > 0 ? fallback_al : 1);
  if (!ptr_expr)
    return fb;
  switch (ptr_expr->kind) {
  case ND_CAST:
    if (is_ptr(ptr_expr->ty) && ptr_expr->m.lhs && ptr_expr->m.lhs->ty) {
      if (is_array(ptr_expr->m.lhs->ty))
        return min_align_p2(effective_lval_align(ptr_expr->m.lhs), fb);
      if (is_ptr(ptr_expr->m.lhs->ty))
        return effective_ptr_target_align(ptr_expr->m.lhs, fb);
    }
    return fb;
  case ND_ADDR:
    return min_align_p2(effective_lval_align(ptr_expr->m.lhs), fb);
  case ND_ADD:
  case ND_SUB:
  case ND_ARITH_ASSIGN: {
    Node *l = ptr_expr->m.lhs, *r = ptr_expr->m.rhs;
    Node *ptr_op = (l && l->ty && is_ptr(l->ty)) ? l
                 : (ptr_expr->kind != ND_ARITH_ASSIGN && r && r->ty && is_ptr(r->ty)) ? r : NULL;
    if (!ptr_op)
      return fb;
    int32_t a = effective_ptr_target_align(ptr_op, fb);
    uint64_t step = (ptr_op->ty->base && ptr_op->ty->base->size > 0)
                    ? (uint64_t)ptr_op->ty->base->size : UINT64_C(1);
    Node *idx_op = (ptr_expr->kind == ND_ARITH_ASSIGN) ? NULL : (ptr_op == l ? r : l);
    uint64_t delta = (idx_op && idx_op->kind == ND_NUM) ? (uint64_t)idx_op->num.val : step;
    return min_align_p2(cap_align_by_offset(a, delta), fb);
  }
  case ND_ASSIGN:
    return effective_ptr_target_align(ptr_expr->m.rhs, fb);
  case ND_STMT_EXPR:
    if (ptr_expr->blk.result && ptr_expr->blk.result->m.lhs)
      return effective_ptr_target_align(ptr_expr->blk.result->m.lhs, fb);
    break;
  case ND_COND:
    return min_align_p2(fb, min_align_p2(effective_ptr_target_align(ptr_expr->ctrl.then, fb),
                                         effective_ptr_target_align(ptr_expr->ctrl.els, fb)));
  case ND_COMMA:
  case ND_CHAIN:
    return effective_ptr_target_align(ptr_expr->m.rhs, fb);
  default:
    break;
  }
  if (ptr_expr->ty && is_array(ptr_expr->ty))
    return min_align_p2(effective_lval_align(ptr_expr), fb);
  if (ptr_expr->ty && is_ptr(ptr_expr->ty) && ptr_expr->ty->base &&
      ptr_expr->ty->base->kind != TY_VOID && ptr_expr->ty->base->align > 0)
    return min_align_p2(ptr_expr->ty->base->align, fb);
  return fb;
}

static int64_t atomic_unqual_size(Type *atomic_ty) {
  if (atomic_ty && atomic_ty->origin && atomic_ty->origin->size > 0 &&
      atomic_ty->origin->size < atomic_ty->size)
    return atomic_ty->origin->size;
  return atomic_ty ? atomic_ty->size : 0;
}

static PirVal emit_stage_padded_atomic_src(PirVal src, int64_t src_sz, int64_t dst_sz,
                                           int32_t dst_al) {
  int slot = emit_entry_alloca(dst_sz, dst_al);
  int p = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%loc_%d\n", p, slot);
  sb_printf(&fc->body_sb, "    memset %%t%d, 0, %" PRIi64 ", align %d\n", p, dst_sz,
            align_floor_pow2(dst_al));
  if (src_sz > 0) {
    sb_printf(&fc->body_sb, "    memcpy %%t%d, %%t%d, %" PRIi64 ", align 1\n", p, src.id, src_sz);
  }
  PirVal v = {p, "ptr"};
  return v;
}

static void emit_volatile_mem_chunks(PirVal dst, PirVal src, bool is_zero, int64_t sz, int32_t align,
                                     bool vol_load, bool vol_store) {
  const char *lsuf = vol_load ? " [volatile]" : "";
  const char *ssuf = vol_store ? " [volatile]" : "";
  int64_t off = 0;
  while (off < sz) {
    int64_t rem = sz - off;
    int32_t step = (rem >= 8 && align >= 8) ? 8
                 : (rem >= 4 && align >= 4) ? 4
                 : (rem >= 2 && align >= 2) ? 2 : 1;
    const char *ct = (step == 8) ? "i64" : (step == 4) ? "i32" : (step == 2) ? "i16" : "i8";
    PirVal dp = emit_ptr_add_imm(dst, off);
    if (is_zero) {
      sb_printf(&fc->body_sb, "    store.%s 0, %%t%d, align %d%s\n", ct, dp.id, step, ssuf);
    } else {
      PirVal sp = emit_ptr_add_imm(src, off);
      int lv = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d%s\n", lv, ct, sp.id, step, lsuf);
      sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %d%s\n", ct, lv, dp.id, step, ssuf);
    }
    off += step;
  }
}

static PirVal emit_atomic_mem_op(AtomicOp op, PirVal addr, PirVal src_ptr, int32_t src_al, Type *ty) {
  const char *it = atomic_int_ty_for_size(ty->size);
  ensure_open_block();
  int64_t sz = ty->size;
  int32_t tmp_al = it ? (int32_t)sz : (ty->align > 0 ? ty->align : 1);
  PirVal tmp = (op != AT_STORE) ? emit_loc_ptr(emit_entry_alloca(sz > 0 ? sz : 1, tmp_al))
                                : pir_void_val();
  if (it) {
    bool split = (sz > 1);
    AtomicAlignBlocks ab = {0, 0, 0};
    if (split)
      ab = emit_atomic_align_begin(addr, sz, "at");
    if (op == AT_LOAD) {
      int raw = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = atomic_load.%s %%t%d [seq_cst]\n", raw, it, addr.id);
      sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %d\n", it, raw, tmp.id, tmp_al);
    } else if (op == AT_STORE) {
      int raw = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d\n", raw, it, src_ptr.id, src_al);
      sb_printf(&fc->body_sb, "    atomic_store.%s %%t%d, %%t%d [seq_cst]\n", it, raw, addr.id);
    } else {
      int new_raw = new_tid(), old_raw = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d\n", new_raw, it, src_ptr.id, src_al);
      sb_printf(&fc->body_sb, "    %%t%d = atomic_rmw.xchg.%s %%t%d, %%t%d [seq_cst]\n",
                old_raw, it, addr.id, new_raw);
      sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %d\n", it, old_raw, tmp.id, tmp_al);
    }
    if (split) {
      emit_atomic_align_slow(&ab, "at", -1);
      emit_atomic_lock_call(op, addr.id, src_ptr.id, tmp.id, sz);
      emit_atomic_align_end(&ab, "at", -1, -1, NULL);
    }
  } else if (sz > 0) {
    emit_atomic_lock_call(op, addr.id, src_ptr.id, tmp.id, sz);
  } else if (op == AT_EXCH) {
    need_atomic_lock_helpers = true;
  }
  return tmp;
}

static PirVal emit_load_node(Node *node, PirVal addr) {
  if (is_bitfield(node)) {
    bool is_vol = ((node->ty->qual & Q_VOLATILE) != 0) ||
                  ((node->m.member->ty->qual & Q_VOLATILE) != 0);
    int32_t base_al = node->m.lhs ? effective_lval_align(node->m.lhs) : 1;
    return emit_bitfield_load(addr, node->m.member, is_vol, node, base_al);
  }
  if (is_mem_val_ty(node->ty) && (node->ty->qual & Q_ATOMIC) && node->ty->size > 0)
    return emit_atomic_mem_op(AT_LOAD, addr, pir_void_val(), 1, node->ty);
  if (is_mem_val_ty(node->ty) && (node->ty->qual & Q_VOLATILE) && node->ty->size > 0) {
    ensure_open_block();
    int32_t al = effective_lval_align(node);
    int slot = emit_entry_alloca(node->ty->size, al);
    PirVal tmp = emit_loc_ptr(slot);
    emit_volatile_mem_chunks(tmp, addr, false, node->ty->size, al, true, false);
    return tmp;
  }
  if (is_mem_val_ty(node->ty) || node->ty->kind == TY_ARRAY ||
      node->ty->kind == TY_VLA || node->ty->kind == TY_FUNC)
    return addr;
  int32_t al = effective_lval_align(node);
  int64_t sz = node->ty->size > 0 ? node->ty->size : 1;
  return emit_load_scalar_ex(addr, node->ty, al, node->mem_order,
                             is_known_aligned_atomic_lval(node, sz),
                             pir_tbaa_tag_for_lval(node));
}

static PirVal emit_store_node(Node *lhs, PirVal val, PirVal addr, Node *rhs_node) {
  ensure_open_block();
  if (is_bitfield(lhs)) {
    bool is_vol = ((lhs->ty->qual & Q_VOLATILE) != 0) ||
                  ((lhs->m.member->ty->qual & Q_VOLATILE) != 0);
    int32_t base_al = lhs->m.lhs ? effective_lval_align(lhs->m.lhs) : 1;
    return emit_bitfield_store(val, addr, lhs->m.member, is_vol, lhs, base_al);
  }
  if (is_mem_val_ty(lhs->ty) && (lhs->ty->qual & Q_ATOMIC)) {
    int64_t orig_sz = atomic_unqual_size(lhs->ty);
    if (rhs_node && rhs_node->ty && rhs_node->ty->size > 0 && rhs_node->ty->size < orig_sz)
      orig_sz = rhs_node->ty->size;
    PirVal src_ptr = val;
    int32_t src_al = rhs_node ? effective_lval_align(rhs_node)
                    : ((lhs->ty->origin && lhs->ty->origin->align > 0)
                           ? align_floor_pow2(lhs->ty->origin->align)
                           : 1);
    if (orig_sz < lhs->ty->size) {
      int32_t stage_al = lhs->ty->align > 0 ? lhs->ty->align : 1;
      src_ptr = emit_stage_padded_atomic_src(val, orig_sz, lhs->ty->size, stage_al);
      src_al = align_floor_pow2(stage_al);
    }
    emit_atomic_mem_op(AT_STORE, addr, src_ptr, src_al, lhs->ty);
    return val;
  }
  if (is_mem_val_ty(lhs->ty) || lhs->ty->kind == TY_ARRAY) {
    bool is_vol = ((get_elem(lhs->ty)->qual & Q_VOLATILE) != 0);
    int64_t copy_sz = is_agg_ty(lhs->ty) ? agg_copy_size(lhs->ty) : lhs->ty->size;
    if (copy_sz > 0) {
      int32_t dst_al = effective_lval_align(lhs);
      int32_t src_al = rhs_node ? effective_lval_align(rhs_node) : dst_al;
      int32_t p2 = dst_al < src_al ? dst_al : src_al;
      if (is_vol) {
        emit_volatile_mem_chunks(addr, val, false, copy_sz, p2, false, true);
      } else {
        bool disjoint =
            (rhs_node && (rhs_node->kind == ND_FUNCALL || rhs_node->kind == ND_EXCH ||
                          (rhs_node->kind == ND_VAR &&
                           (rhs_node->m.var->is_string_lit || rhs_node->m.var->is_compound_lit)) ||
                          (lhs->kind == ND_VAR && rhs_node->kind == ND_VAR &&
                           lhs->m.var != rhs_node->m.var)));
        sb_printf(&fc->body_sb, "    %s %%t%d, %%t%d, %" PRIi64 ", align %d\n",
                  disjoint ? "memcpy" : "memmove", addr.id, val.id, copy_sz, p2);
      }
    }
    return is_vol ? val : addr;
  }
  int32_t al = effective_lval_align(lhs);
  int64_t sz = lhs->ty->size > 0 ? lhs->ty->size : 1;
  emit_store_scalar_ex(val, addr, lhs->ty, al, lhs->mem_order,
                       is_known_aligned_atomic_lval(lhs, sz),
                       pir_tbaa_tag_for_lval(lhs));
  return val;
}

/* =========================================================================
 * 9. Address Evaluation (`gen_addr`)
 * ========================================================================= */

static bool is_under_init_seq_var(Node *n, Obj *target) {
  if (!n || !target)
    return false;
  for (;;) {
    if (n->kind == ND_VAR)
      return n->m.var == target;
    if (n->kind == ND_MEMBER || n->kind == ND_DEREF || n->kind == ND_CAST || n->kind == ND_ADDR) {
      n = n->m.lhs;
      continue;
    }
    if (n->kind == ND_ADD || n->kind == ND_SUB) {
      if (is_under_init_seq_var(n->m.lhs, target))
        return true;
      n = n->m.rhs;
      continue;
    }
    return false;
  }
}

static PirVal gen_addr(Node *node) {
  ensure_open_block();
  switch (node->kind) {
  case ND_VAR: {
    Obj *var = node->m.var;
    if (var->kind == OBJ_INDIR) {
      LocalInfo *li = register_local(var->vptr, false);
      int r = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = load.ptr %%loc_%d, align %d\n", r, li->slot_id, pir_ptr_align());
      PirVal v = {r, "ptr"};
      return v;
    }
    if (var->kind == OBJ_LOCAL) {
      LocalInfo *li = register_local(var, false);
      int r = new_tid();
      if (li->is_byval_param)
        sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%p_%d\n", r, li->slot_id);
      else
        sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%loc_%d\n", r, li->slot_id);
      PirVal v = {r, "ptr"};
      return v;
    }
    /* OBJ_GLOBAL or OBJ_TLS */
    fc_add_ref(var);
    if (var->ty && var->ty->kind == TY_FUNC)
      mark_func_requires_c_cc(var);
    int r = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = addr ", r);
    sb_emit_sym(&fc->body_sb, pir_sym_name(var));
    sb_printf(&fc->body_sb, "\n");
    PirVal v = {r, "ptr"};
    return v;
  }
  case ND_DEREF:
    return gen_expr(node->m.lhs);
  case ND_COMMA:
    gen_expr(node->m.lhs);
    if (is_mem_val_ty(node->m.rhs->ty) && (node->m.rhs->ty->qual & (Q_ATOMIC | Q_VOLATILE)))
      return gen_expr(node->m.rhs);
    return gen_addr(node->m.rhs);
  case ND_CHAIN:
    gen_expr(node->m.lhs);
    return gen_addr(node->m.rhs);
  case ND_MEMBER: {
    bool is_init_target = is_under_init_seq_var(node->m.lhs, fc->init_seq_var);
    PirVal base = (!is_init_target && is_mem_val_ty(node->m.lhs->ty) &&
                   (node->m.lhs->ty->qual & Q_ATOMIC))
                      ? gen_expr(node->m.lhs)
                      : gen_addr(node->m.lhs);
    return emit_ptr_add_imm(base, node->m.member->offset);
  }
  case ND_ASSIGN:
  case ND_COND:
  case ND_CAST:
  case ND_FUNCALL:
  case ND_EXCH:
  case ND_STMT_EXPR:
    if (is_mem_val_ty(node->ty))
      return gen_expr(node);
    break;
  default:
    break;
  }
  error_tok(node->tok, "not an lvalue");
}

/* =========================================================================
 * 10. Expression Evaluation (`gen_expr`)
 * ========================================================================= */

static Obj *unwrap_direct_callee(Node *expr) {
  while (expr->kind == ND_CAST && is_ptr(expr->ty))
    expr = expr->m.lhs;
  if (expr->kind == ND_ADDR)
    expr = expr->m.lhs;
  if (expr->kind == ND_VAR && expr->m.var->ty->kind == TY_FUNC)
    return expr->m.var;
  return NULL;
}

static bool is_zero_size_agg(Type *ty) {
  return ty->size <= 0 && is_agg_ty(ty);
}

static bool can_use_direct_call(Obj *direct, Type *fnty, Obj *call_args) {
  if (!direct || direct->asm_name || direct->alias_name || direct->ty->is_oldstyle ||
      fnty->is_oldstyle || direct->ty->is_variadic != fnty->is_variadic)
    return false;
  Type *dr = abi_ret_type(direct->ty->return_ty), *cr = abi_ret_type(fnty->return_ty);
  bool drb = is_mem_val_ty(dr) && dr->size > 0;
  bool crb = is_mem_val_ty(cr) && cr->size > 0;
  if (drb != crb)
    return false;
  if (drb ? strcmp(get_pir_agg_type_name(dr), get_pir_agg_type_name(cr)) != 0
          : (strcmp(pir_ret_ty_name(dr), pir_ret_ty_name(cr)) != 0 ||
             strcmp(pir_int_ext_attr(dr), pir_int_ext_attr(cr)) != 0))
    return false;
  Obj *dp = direct->ty->param_list, *ca = call_args;
  for (;;) {
    while (dp && is_zero_size_agg(dp->ty)) dp = dp->param_next;
    while (ca && is_zero_size_agg(ca->ty)) ca = ca->param_next;
    if (!dp)
      return direct->ty->is_variadic || !ca;
    if (!ca)
      return false;
    bool dm = is_mem_val_ty(dp->ty), cm = is_mem_val_ty(ca->ty);
    if (dm != cm)
      return false;
    if (dm ? (strcmp(get_pir_agg_type_name(dp->ty), get_pir_agg_type_name(ca->ty)) != 0 &&
              !((dp->ty->qual & Q_ATOMIC) && is_compatible(unqual(dp->ty), unqual(ca->ty))))
           : (strcmp(pir_abi_scalar_ty_name(dp->ty), pir_abi_scalar_ty_name(ca->ty)) != 0 ||
              strcmp(pir_int_ext_attr(dp->ty), pir_int_ext_attr(ca->ty)) != 0))
      return false;
    dp = dp->param_next;
    ca = ca->param_next;
  }
}

static bool try_lower_stdlib_call(Obj *direct, int arg_cnt, PirVal *arg_vals,
                                  Type **arg_tys, Type *rty, PirVal *out) {
  if (opt_no_builtin || !direct || direct->is_definition || direct->is_static ||
      direct->is_weak || !direct->name)
    return false;
  const char *name = direct->name;
  const char *op = NULL;
  const char *want_ty = NULL;
  int want_args = 0;

  if (arg_cnt == 1) {
    if (!strcmp(name, "fabs") && rty->kind == TY_DOUBLE)       { op = "fabs";   want_ty = "f64"; want_args = 1; }
    else if (!strcmp(name, "fabsf") && rty->kind == TY_FLOAT)  { op = "fabs";   want_ty = "f32"; want_args = 1; }
    else if (!strcmp(name, "floor") && rty->kind == TY_DOUBLE) { op = "floor";  want_ty = "f64"; want_args = 1; }
    else if (!strcmp(name, "floorf") && rty->kind == TY_FLOAT) { op = "floor";  want_ty = "f32"; want_args = 1; }
    else if (!strcmp(name, "ceil") && rty->kind == TY_DOUBLE)  { op = "ceil";   want_ty = "f64"; want_args = 1; }
    else if (!strcmp(name, "ceilf") && rty->kind == TY_FLOAT)  { op = "ceil";   want_ty = "f32"; want_args = 1; }
    else if (!strcmp(name, "trunc") && rty->kind == TY_DOUBLE) { op = "ftrunc"; want_ty = "f64"; want_args = 1; }
    else if (!strcmp(name, "truncf") && rty->kind == TY_FLOAT) { op = "ftrunc"; want_ty = "f32"; want_args = 1; }
    else if (!strcmp(name, "round") && rty->kind == TY_DOUBLE) { op = "round";  want_ty = "f64"; want_args = 1; }
    else if (!strcmp(name, "roundf") && rty->kind == TY_FLOAT) { op = "round";  want_ty = "f32"; want_args = 1; }
    else if (!opt_math_errno && !strcmp(name, "sqrt") && rty->kind == TY_DOUBLE)  { op = "fsqrt"; want_ty = "f64"; want_args = 1; }
    else if (!opt_math_errno && !strcmp(name, "sqrtf") && rty->kind == TY_FLOAT)  { op = "fsqrt"; want_ty = "f32"; want_args = 1; }
    else if (!strcmp(name, "abs") && rty->kind == TY_INT && !rty->is_unsigned)        { op = "abs"; want_ty = pir_scalar_ty_name(rty); want_args = 1; }
    else if (!strcmp(name, "labs") && rty->kind == TY_LONG && !rty->is_unsigned)      { op = "abs"; want_ty = pir_scalar_ty_name(rty); want_args = 1; }
    else if (!strcmp(name, "llabs") && rty->kind == TY_LONGLONG && !rty->is_unsigned) { op = "abs"; want_ty = pir_scalar_ty_name(rty); want_args = 1; }
  } else if (arg_cnt == 2) {
    if (!strcmp(name, "fmin") && rty->kind == TY_DOUBLE)       { op = "fmin"; want_ty = "f64"; want_args = 2; }
    else if (!strcmp(name, "fminf") && rty->kind == TY_FLOAT)  { op = "fmin"; want_ty = "f32"; want_args = 2; }
    else if (!strcmp(name, "fmax") && rty->kind == TY_DOUBLE)  { op = "fmax"; want_ty = "f64"; want_args = 2; }
    else if (!strcmp(name, "fmaxf") && rty->kind == TY_FLOAT)  { op = "fmax"; want_ty = "f32"; want_args = 2; }
  } else if (arg_cnt == 3 && !opt_math_errno) {
    if (!strcmp(name, "fma") && rty->kind == TY_DOUBLE)        { op = "fma"; want_ty = "f64"; want_args = 3; }
    else if (!strcmp(name, "fmaf") && rty->kind == TY_FLOAT)   { op = "fma"; want_ty = "f32"; want_args = 3; }
  }
  if (!op || arg_cnt != want_args)
    return false;
  for (int i = 0; i < want_args; i++) {
    if (!arg_vals[i].ty || strcmp(arg_vals[i].ty, want_ty) != 0 ||
        !arg_tys[i] || arg_tys[i]->kind != rty->kind ||
        arg_tys[i]->is_unsigned != rty->is_unsigned)
      return false;
  }
  ensure_open_block();
  int r = new_tid();
  if (want_args == 1)
    sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d\n", r, op, want_ty, arg_vals[0].id);
  else if (want_args == 2)
    sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", r, op, want_ty, arg_vals[0].id, arg_vals[1].id);
  else
    sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d, %%t%d%s\n",
              r, op, want_ty, arg_vals[0].id, arg_vals[1].id, arg_vals[2].id,
              opt_fast_math ? " [fast]" : "");
  *out = (PirVal){r, want_ty};
  return true;
}

static PirVal gen_funcall(Node *node) {
  ensure_open_block();
  Type *fnty = get_func_ty(node->call.expr);
  Obj *direct = unwrap_direct_callee(node->call.expr);
  bool use_direct = can_use_direct_call(direct, fnty, node->call.args);
  bool use_direct_sig = !use_direct && direct != NULL;

  PirVal fn_ptr = pir_void_val();
  if (!use_direct && !use_direct_sig) {
    fn_ptr = gen_expr(node->call.expr);
  }

  /* Count & evaluate all arguments into SSA values BEFORE emitting the call. */
  int arg_cnt = 0;
  for (Obj *a = node->call.args; a; a = a->param_next)
    arg_cnt++;

  Type *sig_fnty = use_direct ? direct->ty : fnty;
  PirVal *arg_vals = arg_cnt ? calloc((size_t)arg_cnt, sizeof(PirVal)) : NULL;
  Type **arg_tys = arg_cnt ? calloc((size_t)arg_cnt, sizeof(Type *)) : NULL;
  Obj *fp_cur = (!sig_fnty->is_oldstyle) ? sig_fnty->param_list : NULL;
  int idx = 0;
  for (Obj *a = node->call.args; a; a = a->param_next, idx++) {
    arg_tys[idx] = a->ty;
    if (a->ty->size <= 0 && is_agg_ty(a->ty)) {
      gen_expr(a->arg_expr);
      arg_vals[idx] = pir_void_val();
    } else {
      while (fp_cur && fp_cur->ty->size <= 0 && is_agg_ty(fp_cur->ty))
        fp_cur = fp_cur->param_next;
      Obj *dp = fp_cur;
      if (fp_cur)
        fp_cur = fp_cur->param_next;

      PirVal av = gen_expr(a->arg_expr);
      /* Stage under-aligned or smaller non-atomic aggregate byval args into an aligned stack slot */
      if (is_mem_val_ty(a->ty)) {
        Type *dst_ty = (dp && is_mem_val_ty(dp->ty)) ? dp->ty : a->ty;
        int64_t asz = agg_copy_size(a->ty);
        int32_t req_al = align_floor_pow2(dst_ty->align > 0 ? dst_ty->align : 1);
        int32_t eff_al = effective_lval_align(a->arg_expr);
        if ((dst_ty->qual & Q_ATOMIC) && (asz < dst_ty->size || eff_al < req_al)) {
          av = emit_stage_padded_atomic_src(av, asz, dst_ty->size, req_al);
        } else if (asz > 0 && eff_al < req_al) {
          int slot = emit_entry_alloca(asz, req_al);
          int sp = new_tid();
          sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%loc_%d\n", sp, slot);
          sb_printf(&fc->body_sb, "    memcpy %%t%d, %%t%d, %" PRIi64 ", align %d\n",
                    sp, av.id, asz, eff_al);
          av.id = sp;
          av.ty = "ptr";
        }
      } else if (strcmp(av.ty, pir_scalar_ty_name(a->ty)) != 0) {
        av = emit_cast_val(av, a->arg_expr->ty, a->ty);
      }
      arg_vals[idx] = av;
    }
  }

  /* Count fixed parameters for variadic tagging */
  int fixed_cnt = 0;
  if (!sig_fnty->is_oldstyle) {
    for (Obj *p = sig_fnty->param_list; p; p = p->param_next)
      if (!(p->ty->size <= 0 && is_agg_ty(p->ty)))
        fixed_cnt++;
  } else {
    fixed_cnt = arg_cnt;
  }

  /* Promote narrow _BitInt arguments to i32 when required by Darwin ARM64 ABI
   * or to C `int` (i16 on 16-bit targets, i32 otherwise) when passed as variadic
   * arguments (where PIR carries no signext tag). */
  {
    int pir_int_bytes = (int)ty_int->size;
    int va_min_bits = pir_int_bytes * 8;
    const char *va_int_ty = (pir_int_bytes == 2) ? "i16" : "i32";
    int p_idx = 0;
    for (int i = 0; i < arg_cnt; i++) {
      if (arg_tys[i]->size <= 0 && is_agg_ty(arg_tys[i]))
        continue;
      bool is_va_extra = sig_fnty->is_variadic && p_idx >= fixed_cnt;
      if (!is_mem_val_ty(arg_tys[i])) {
        const char *promo_ty = NULL;
        if (is_darwin_a64_bitint_i32_abi(arg_tys[i]))
          promo_ty = "i32";
        else if (is_va_extra && arg_tys[i]->kind == TY_BITINT && arg_tys[i]->bit_cnt < va_min_bits)
          promo_ty = va_int_ty;
        if (promo_ty && strcmp(arg_vals[i].ty, promo_ty) != 0) {
          ensure_open_block();
          int ext = new_tid();
          sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d\n", ext,
                    arg_tys[i]->is_unsigned ? "zext" : "sext", promo_ty, arg_vals[i].id);
          arg_vals[i].id = ext;
          arg_vals[i].ty = promo_ty;
        }
      }
      p_idx++;
    }
  }

  Type *rty = node->ty;
  if (use_direct) {
    PirVal intrin_res;
    if (try_lower_stdlib_call(direct, arg_cnt, arg_vals, arg_tys, rty, &intrin_res)) {
      free(arg_vals);
      free(arg_tys);
      return intrin_res;
    }
    fc_add_ref(direct);
  } else if (use_direct_sig) {
    fc_add_ref(direct);
    mark_func_requires_c_cc(direct);
  }

  bool has_retbuf = is_mem_val_ty(rty) && rty->size > 0;
  LocalInfo *rb_li = NULL;
  if (has_retbuf) {
    if (!node->call.rtn_buf)
      internal_error();
    rb_li = register_local(node->call.rtn_buf, false);
  }

  bool has_scalar_ret = !has_retbuf && rty->kind != TY_VOID && !(is_agg_ty(rty) && rty->size == 0);
  int res_id = has_scalar_ret ? new_tid() : -1;

  ensure_open_block();
  sb_printf(&fc->body_sb, "    ");
  if (has_scalar_ret)
    sb_printf(&fc->body_sb, "%%t%d = ", res_id);

  if (use_direct) {
    sb_printf(&fc->body_sb, "call ");
    sb_emit_sym(&fc->body_sb, pir_sym_name(direct));
    sb_printf(&fc->body_sb, "(");
  } else if (use_direct_sig) {
    const char *sig_name = get_pir_sig_for_call(fnty, node->call.args);
    sb_printf(&fc->body_sb, "call ");
    sb_emit_sym(&fc->body_sb, pir_sym_name(direct));
    sb_printf(&fc->body_sb, " : @%s(", sig_name);
  } else {
    const char *sig_name = get_pir_sig_for_call(fnty, node->call.args);
    sb_printf(&fc->body_sb, "call_indirect @%s, %%t%d(", sig_name, fn_ptr.id);
  }

  bool first = true;
  if (has_retbuf) {
    sb_printf(&fc->body_sb, "%%loc_%d", rb_li->slot_id);
    first = false;
  }
  int passed = 0;
  for (int i = 0; i < arg_cnt; i++) {
    if (arg_tys[i]->size <= 0 && is_agg_ty(arg_tys[i]))
      continue;
    if (!first)
      sb_printf(&fc->body_sb, ", ");
    first = false;
    bool is_va_extra = sig_fnty->is_variadic && passed >= fixed_cnt;
    if (is_mem_val_ty(arg_tys[i])) {
      if (is_va_extra)
        sb_printf(&fc->body_sb, "%%t%d: byval(@%s)", arg_vals[i].id,
                  get_pir_agg_type_name(unqual(arg_tys[i])));
      else
        sb_printf(&fc->body_sb, "%%t%d", arg_vals[i].id);
    } else {
      sb_printf(&fc->body_sb, "%%t%d", arg_vals[i].id);
    }
    passed++;
  }
  sb_printf(&fc->body_sb, ")\n");

  free(arg_vals);
  free(arg_tys);

  if (has_retbuf) {
    int rp = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%loc_%d\n", rp, rb_li->slot_id);
    PirVal v = {rp, "ptr"};
    return v;
  }
  if (has_scalar_ret) {
    const char *st = pir_scalar_ty_name(rty);
    if (is_darwin_a64_bitint_i32_abi(rty) && strcmp(st, "i32") != 0) {
      int tr = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = trunc.%s %%t%d\n", tr, st, res_id);
      PirVal v = {tr, st};
      return emit_bitint_norm(v, rty);
    }
    PirVal v = {res_id, st};
    return emit_bitint_norm(v, rty);
  }
  return pir_void_val();
}

static PirVal gen_expr_with_null_lhs(NodeKind kind, Node *orig_lhs, Type *ty, Node *rhs, PirVal lhs_val) {
  Type *null_ty = ty;
  PirVal promoted_val = lhs_val;
  if (orig_lhs && is_bitfield(orig_lhs) && ty->kind != TY_BITINT) {
    int int_bits = (int)(ty_int->size * 8);
    int bw = orig_lhs->m.member->bit_width;
    if (bw < int_bits) {
      null_ty = ty_int;
    } else if (bw == int_bits) {
      null_ty = ty->is_unsigned ? ty_uint : ty_int;
    }
    if (null_ty != ty && strcmp(lhs_val.ty, pir_scalar_ty_name(null_ty)) != 0)
      promoted_val = emit_cast_val(lhs_val, ty, null_ty);
  }

  PirVal saved = fc->null_expr_val;
  bool saved_has = fc->has_null_expr_val;
  fc->null_expr_val = promoted_val;
  fc->has_null_expr_val = true;

  Node null = {.kind = ND_NULL_EXPR, .ty = null_ty, .tok = rhs->tok};
  Node expr = {.kind = kind, .m.lhs = &null, .m.rhs = rhs, .tok = rhs->tok};
  add_type(&expr);
  Node *casted = new_cast(&expr, ty);
  PirVal res = gen_expr(casted);

  fc->null_expr_val = saved;
  fc->has_null_expr_val = saved_has;
  return res;
}

static PirVal gen_ckd_arith(Node *node) {
  /* Evaluate checked overflow arithmetic:
   * - When lhs, rhs, and res_ty have identical standard integer type & signedness:
   *   emit native PIR `{add,sub,mul}_ovf_{s,u}.<T>` directly!
   * - For mixed <= 64-bit / _Bool / _BitInt operands/result: widen to i128, compute exact op,
   *   truncate to res_ty, re-extend back to i128, overflow = (reextended != exact).
   * - When any operand or result is TY_INT128: use PIR *_ovf_{s,u}.i128 directly. */
  ensure_open_block();
  Type *res_ty = node->m.target->ty->base;
  Type *lty = node->m.lhs->ty;
  Type *rty = node->m.rhs->ty;
  if (is_bitint_mem(res_ty) || is_bitint_mem(lty) || is_bitint_mem(rty))
    error_tok(node->tok, "wide _BitInt(>64) is not supported in checked arithmetic");

  bool l_is128 = (lty->kind == TY_INT128);
  bool r_is128 = (rty->kind == TY_INT128);
  bool res_is128 = (res_ty->kind == TY_INT128);
  bool lu = lty->is_unsigned || lty->kind == TY_BOOL;
  bool ru = rty->is_unsigned || rty->kind == TY_BOOL;
  bool resu = res_ty->is_unsigned || res_ty->kind == TY_BOOL;
  bool has_i128 = l_is128 || r_is128 || res_is128;

  const char *op = (node->arith_kind == ND_ADD) ? "add"
                 : (node->arith_kind == ND_SUB) ? "sub" : "mul";
  int32_t dst_al = effective_ptr_target_align(node->m.target, res_ty->align);

  const char *rt = pir_scalar_ty_name(res_ty);
  bool native_match = (lty->kind != TY_BITINT && rty->kind != TY_BITINT && res_ty->kind != TY_BITINT &&
                       lty->kind != TY_BOOL && rty->kind != TY_BOOL && res_ty->kind != TY_BOOL &&
                       lu == ru && ru == resu &&
                       strcmp(pir_scalar_ty_name(lty), rt) == 0 &&
                       strcmp(pir_scalar_ty_name(rty), rt) == 0);

  if (native_match) {
    PirVal dst_ptr = gen_expr(node->m.target);
    PirVal lv = gen_expr(node->m.lhs);
    PirVal rv = gen_expr(node->m.rhs);
    if (strcmp(lv.ty, rt) != 0)
      lv = emit_cast_val(lv, lty, res_ty);
    if (strcmp(rv.ty, rt) != 0)
      rv = emit_cast_val(rv, rty, res_ty);
    int exact = new_tid();
    int ovf = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d, %%t%d = %s_ovf_%s.%s %%t%d, %%t%d\n",
              exact, ovf, op, resu ? "u" : "s", rt, lv.id, rv.id);
    emit_store_scalar((PirVal){exact, rt}, dst_ptr, res_ty, dst_al);
    PirVal res = {ovf, "i8"};
    return res;
  }

  bool use_ovf_u = false;
  if (has_i128) {
    bool can_s128 = (!l_is128 || !lu) && (!r_is128 || !ru);
    bool can_u128 = lu && ru;
    if (res_is128) {
      if (!resu && can_s128)
        use_ovf_u = false;
      else if (resu && can_u128)
        use_ovf_u = true;
      else
        error_tok(node->tok, "mixed signed/unsigned __int128 is not supported in checked arithmetic");
    } else {
      if (can_s128)
        use_ovf_u = false;
      else if (can_u128)
        use_ovf_u = true;
      else
        error_tok(node->tok, "mixed signed/unsigned __int128 is not supported in checked arithmetic");
    }
  }

  PirVal dst_ptr = gen_expr(node->m.target);
  PirVal lv = gen_expr(node->m.lhs);
  PirVal rv = gen_expr(node->m.rhs);

  int l128 = lv.id;
  if (!l_is128) {
    l128 = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = %s.i128 %%t%d\n", l128, lu ? "zext" : "sext", lv.id);
  }
  int r128 = rv.id;
  if (!r_is128) {
    r128 = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = %s.i128 %%t%d\n", r128, ru ? "zext" : "sext", rv.id);
  }

  if (has_i128) {
    int exact = new_tid();
    int ovf128 = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d, %%t%d = %s_ovf_%s.i128 %%t%d, %%t%d\n",
              exact, ovf128, op, use_ovf_u ? "u" : "s", l128, r128);
    if (res_is128) {
      emit_store_scalar((PirVal){exact, "i128"}, dst_ptr, res_ty, dst_al);
      PirVal res = {ovf128, "i8"};
      return res;
    }
    int trunc_v = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = trunc.%s %%t%d\n", trunc_v, rt, exact);
    PirVal store_v = emit_bitint_norm((PirVal){trunc_v, rt}, res_ty);
    emit_store_scalar(store_v, dst_ptr, res_ty, dst_al);

    int back128 = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = %s.i128 %%t%d\n",
              back128, resu ? "zext" : "sext", store_v.id);
    int ovf_tr = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = cmp_ne.i128 %%t%d, %%t%d\n", ovf_tr, back128, exact);
    int ovf = 0;
    if (node->arith_kind == ND_SUB && use_ovf_u && !resu) {
      /* Unsigned 128-bit a - b fits in signed res_ty iff sext(trunc(exact)) == exact
       * AND the sign of exact agrees with the unsigned borrow ovf128. */
      int exact_neg = new_tid();
      int sign_bad = new_tid();
      ovf = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = cmp_lt_s.i128 %%t%d, 0\n", exact_neg, exact);
      sb_printf(&fc->body_sb, "    %%t%d = xor.i8 %%t%d, %%t%d\n", sign_bad, ovf128, exact_neg);
      sb_printf(&fc->body_sb, "    %%t%d = or.i8 %%t%d, %%t%d\n", ovf, ovf_tr, sign_bad);
    } else {
      ovf = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = or.i8 %%t%d, %%t%d\n", ovf, ovf128, ovf_tr);
      if (use_ovf_u != resu) {
        int ovf_sign = new_tid();
        int ovf2 = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = cmp_lt_s.i128 %%t%d, 0\n", ovf_sign, exact);
        sb_printf(&fc->body_sb, "    %%t%d = or.i8 %%t%d, %%t%d\n", ovf2, ovf, ovf_sign);
        ovf = ovf2;
      }
    }
    PirVal res = {ovf, "i8"};
    return res;
  }

  int exact = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = %s.i128 %%t%d, %%t%d\n", exact, op, l128, r128);

  int trunc_v = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = trunc.%s %%t%d\n", trunc_v, rt, exact);
  PirVal store_v = emit_bitint_norm((PirVal){trunc_v, rt}, res_ty);
  emit_store_scalar(store_v, dst_ptr, res_ty, dst_al);

  int back128 = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = %s.i128 %%t%d\n",
            back128, resu ? "zext" : "sext", store_v.id);
  int ovf = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = cmp_ne.i128 %%t%d, %%t%d\n", ovf, back128, exact);
  PirVal res = {ovf, "i8"};
  return res;
}

static bool is_decayed_va_list_param(Type *ty) {
  return ty && ty->kind == TY_PTR && ty->base && ty->base->kind == TY_STRUCT;
}

static bool is_direct_scalar_local(Node *node, LocalInfo **out_li) {
  if (!node || node->kind != ND_VAR)
    return false;
  Obj *var = node->m.var;
  if (var->kind != OBJ_LOCAL)
    return false;
  if (is_mem_val_ty(node->ty) || node->ty->kind == TY_ARRAY ||
      node->ty->kind == TY_VLA || node->ty->kind == TY_FUNC)
    return false;
  LocalInfo *li = register_local(var, false);
  if (li->is_byval_param)
    return false;
  *out_li = li;
  return true;
}

static PirVal emit_load_local_slot(LocalInfo *li, Type *ty) {
  ensure_open_block();
  const char *pt = pir_scalar_ty_name(ty);
  int32_t al = li->align > 0 ? li->align : pir_scalar_align(ty);
  int32_t p2 = align_floor_pow2(al);
  int r = new_tid();
  char lbuf[32];
  snprintf(lbuf, sizeof(lbuf), "%%loc_%d", li->slot_id);
  if (ty->qual & Q_ATOMIC) {
    emit_atomic_scalar_raw(AT_LOAD, r, pt, -1, lbuf, 5);
  } else {
    uint8_t tbaa = pir_tbaa_tag_for_type(ty, false);
    if (tbaa != 0u && !(ty->qual & Q_VOLATILE))
      sb_printf(&fc->body_sb, "    %%t%d = load.%s %s, align %d, tbaa %u\n",
                r, pt, lbuf, p2, (unsigned)tbaa);
    else
      sb_printf(&fc->body_sb, "    %%t%d = load.%s %s, align %d%s\n",
                r, pt, lbuf, p2, (ty->qual & Q_VOLATILE) ? " [volatile]" : "");
  }
  PirVal res = {r, pt};
  return emit_bitint_norm(res, ty);
}

static void emit_store_local_slot(PirVal val, LocalInfo *li, Type *ty) {
  ensure_open_block();
  const char *pt = pir_scalar_ty_name(ty);
  int32_t al = li->align > 0 ? li->align : pir_scalar_align(ty);
  int32_t p2 = align_floor_pow2(al);
  char lbuf[32];
  snprintf(lbuf, sizeof(lbuf), "%%loc_%d", li->slot_id);
  if (ty->qual & Q_ATOMIC) {
    emit_atomic_scalar_raw(AT_STORE, -1, pt, val.id, lbuf, 5);
  } else {
    uint8_t tbaa = pir_tbaa_tag_for_type(ty, false);
    if (tbaa != 0u && !(ty->qual & Q_VOLATILE))
      sb_printf(&fc->body_sb, "    store.%s %%t%d, %s, align %d, tbaa %u\n",
                pt, val.id, lbuf, p2, (unsigned)tbaa);
    else
      sb_printf(&fc->body_sb, "    store.%s %%t%d, %s, align %d%s\n",
                pt, val.id, lbuf, p2, (ty->qual & Q_VOLATILE) ? " [volatile]" : "");
  }
}

static int emit_cas_inline_attempt(PirVal addr, PirVal old_ptr, PirVal eff_old, PirVal eff_new,
                                   Node *new_node, const char *it, bool is_agg_cas, bool is_fp,
                                   bool pad_old, bool pad_new, int64_t old_sz, int32_t stage_al,
                                   int32_t p2_old, const char *done_pfx, int done_bid,
                                   bool pass_ok_arg, uint8_t order) {
  int exp_id = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d\n", exp_id, it, eff_old.id, p2_old);
  int new_id = eff_new.id;
  if (is_agg_cas) {
    int32_t new_al = pad_new ? stage_al : effective_lval_align(new_node);
    int32_t p2_new = align_floor_pow2(new_al);
    new_id = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = load.%s %%t%d, align %d\n", new_id, it, eff_new.id, p2_new);
  } else if (is_fp) {
    new_id = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = bitcast.%s %%t%d\n", new_id, it, eff_new.id);
  }
  int actual = new_tid(), ok = new_tid();
  sb_printf(&fc->body_sb,
            "    %%t%d, %%t%d = atomic_cmpxchg.%s %%t%d, %%t%d, %%t%d [%s, %s]\n",
            actual, ok, it, addr.id, exp_id, new_id,
            pir_order_str(order, true, true), pir_cas_fail_order_str(order));
  int b_fail = new_bid();
  if (pass_ok_arg) {
    sb_printf(&fc->body_sb, "    br %%t%d, %s_%d(%%t%d), cas_fail_%d\n",
              ok, done_pfx, done_bid, ok, b_fail);
  } else {
    sb_printf(&fc->body_sb, "    br %%t%d, %s_%d, cas_fail_%d\n",
              ok, done_pfx, done_bid, b_fail);
  }
  fc->terminated = true;

  sb_printf(&fc->body_sb, "\ncas_fail_%d:\n", b_fail);
  fc->terminated = false;
  sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %d\n", it, actual, eff_old.id, p2_old);
  if (pad_old) {
    sb_printf(&fc->body_sb, "    memcpy %%t%d, %%t%d, %" PRIi64 ", align 1\n",
              old_ptr.id, eff_old.id, old_sz);
  }
  if (pass_ok_arg) {
    sb_printf(&fc->body_sb, "    jmp %s_%d(%%t%d)\n", done_pfx, done_bid, ok);
  } else {
    sb_printf(&fc->body_sb, "    jmp %s_%d\n", done_pfx, done_bid);
  }
  fc->terminated = true;
  return ok;
}

static int emit_cas_lock_call(PirVal addr, PirVal old_ptr, PirVal eff_old, PirVal des_p,
                              int64_t cas_sz, bool pad_old, int64_t old_sz,
                              const char *done_pfx, int done_bid, bool pass_ok_arg) {
  need_atomic_lock_helpers = true;
  int sz_id = new_tid(), ok = new_tid();
  sb_printf(&fc->body_sb, "    %%t%d = const.%s %" PRIi64 "\n", sz_id, pir_ptr_int_ty(), cas_sz);
  sb_printf(&fc->body_sb,
            "    %%t%d = call @__pir_atomic_cas_n(%%t%d, %%t%d, %%t%d, %%t%d)\n",
            ok, addr.id, eff_old.id, des_p.id, sz_id);
  if (pad_old) {
    int b_fail = new_bid();
    if (pass_ok_arg)
      sb_printf(&fc->body_sb, "    br %%t%d, %s_%d(%%t%d), cas_sfail_%d\n", ok, done_pfx, done_bid, ok, b_fail);
    else
      sb_printf(&fc->body_sb, "    br %%t%d, %s_%d, cas_sfail_%d\n", ok, done_pfx, done_bid, b_fail);
    fc->terminated = true;
    sb_printf(&fc->body_sb, "\ncas_sfail_%d:\n", b_fail);
    fc->terminated = false;
    sb_printf(&fc->body_sb, "    memcpy %%t%d, %%t%d, %" PRIi64 ", align 1\n",
              old_ptr.id, eff_old.id, old_sz);
  }
  if (pass_ok_arg || pad_old) {
    if (pass_ok_arg)
      sb_printf(&fc->body_sb, "    jmp %s_%d(%%t%d)\n", done_pfx, done_bid, ok);
    else
      sb_printf(&fc->body_sb, "    jmp %s_%d\n", done_pfx, done_bid);
    fc->terminated = true;
  }
  return ok;
}

static void name_labels(Node *lbl);

static PirVal gen_expr(Node *node) {
  if (!node)
    return pir_void_val();
  emit_loc_if_needed(node->tok);
  ensure_open_block();

  switch (node->kind) {
  case ND_NULL_EXPR:
    if (fc->has_null_expr_val) {
      fc->has_null_expr_val = false;
      return fc->null_expr_val;
    }
    return pir_void_val();

  case ND_UNREACHABLE:
    sb_printf(&fc->body_sb, "    unreachable\n");
    fc->terminated = true;
    return pir_void_val();

  case ND_TRAP:
    sb_printf(&fc->body_sb, "    trap\n");
    fc->terminated = true;
    return pir_void_val();

  case ND_CLZ:
  case ND_CTZ:
  case ND_POPCNT:
  case ND_BSWAP:
  case ND_BITREV:
  case ND_ABS:
  case ND_FABS:
  case ND_FSQRT:
  case ND_FLOOR:
  case ND_CEIL:
  case ND_FTRUNC:
  case ND_ROUND: {
    PirVal lv = gen_expr(node->m.lhs);
    ensure_open_block();
    const char *op = node->kind == ND_CLZ ? "clz"
                   : node->kind == ND_CTZ ? "ctz"
                   : node->kind == ND_POPCNT ? "popcnt"
                   : node->kind == ND_BSWAP ? "bswap"
                   : node->kind == ND_BITREV ? "bitrev"
                   : node->kind == ND_ABS ? "abs"
                   : node->kind == ND_FABS ? "fabs"
                   : node->kind == ND_FSQRT ? "fsqrt"
                   : node->kind == ND_FLOOR ? "floor"
                   : node->kind == ND_CEIL ? "ceil"
                   : node->kind == ND_FTRUNC ? "ftrunc" : "round";
    const char *nz = (node->kind == ND_CLZ || node->kind == ND_CTZ) ? " [nonzero]" : "";
    int r = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d%s\n", r, op, lv.ty, lv.id, nz);
    PirVal res = {r, lv.ty};
    if (node->kind == ND_CLZ || node->kind == ND_CTZ || node->kind == ND_POPCNT) {
      const char *rt = pir_scalar_ty_name(node->ty);
      if (strcmp(res.ty, rt) != 0)
        res = emit_cast_val(res, node->m.lhs->ty, node->ty);
    }
    return res;
  }

  case ND_ROTL:
  case ND_ROTR:
  case ND_FMIN:
  case ND_FMAX: {
    PirVal lv = gen_expr(node->m.lhs);
    PirVal rv = gen_expr(node->m.rhs);
    ensure_open_block();
    const char *op = node->kind == ND_ROTL ? "rotl"
                   : node->kind == ND_ROTR ? "rotr"
                   : node->kind == ND_FMIN ? "fmin" : "fmax";
    int r = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", r, op, lv.ty, lv.id, rv.id);
    return (PirVal){r, lv.ty};
  }

  case ND_COPYSIGN: {
    PirVal lv = gen_expr(node->m.lhs);
    PirVal rv = gen_expr(node->m.rhs);
    ensure_open_block();
    bool is_f32 = (strcmp(lv.ty, "f32") == 0);
    const char *ity = is_f32 ? "i32" : "i64";
    const char *mag_mask = is_f32 ? "0x7fffffff" : "0x7fffffffffffffff";
    const char *sgn_mask = is_f32 ? "0x80000000" : "0x8000000000000000";
    int li = new_tid();
    int ri = new_tid();
    int mag = new_tid();
    int sgn = new_tid();
    int comb = new_tid();
    int r = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = bitcast.%s %%t%d\n", li, ity, lv.id);
    sb_printf(&fc->body_sb, "    %%t%d = bitcast.%s %%t%d\n", ri, ity, rv.id);
    sb_printf(&fc->body_sb, "    %%t%d = and.%s %%t%d, %s\n", mag, ity, li, mag_mask);
    sb_printf(&fc->body_sb, "    %%t%d = and.%s %%t%d, %s\n", sgn, ity, ri, sgn_mask);
    sb_printf(&fc->body_sb, "    %%t%d = or.%s %%t%d, %%t%d\n", comb, ity, mag, sgn);
    sb_printf(&fc->body_sb, "    %%t%d = bitcast.%s %%t%d\n", r, lv.ty, comb);
    return (PirVal){r, lv.ty};
  }

  case ND_FMA: {
    PirVal av = gen_expr(node->m.lhs);
    PirVal bv = gen_expr(node->m.rhs);
    PirVal cv = gen_expr(node->m.target);
    ensure_open_block();
    int r = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = fma.%s %%t%d, %%t%d, %%t%d%s\n",
              r, av.ty, av.id, bv.id, cv.id, opt_fast_math ? " [fast]" : "");
    return (PirVal){r, av.ty};
  }

  case ND_NUM: {
    if (is_complex(node->ty)) {
      Type *et = complex_elem_ty(node->ty);
      FPVal fv_re = {0}, fv_im = {0};
      if (et->kind == TY_FLOAT) {
        fv_re.f = (float)node->num.fval;
        fv_im.f = (float)node->num.fval_im;
      } else {
        fv_re.d = (double)node->num.fval;
        fv_im.d = (double)node->num.fval_im;
      }
      PirVal re = emit_const_float(et, &fv_re);
      PirVal im = emit_const_float(et, &fv_im);
      return emit_complex_pack(re, im, node->ty);
    }
    if (is_flonum(node->ty)) {
      FPVal fval = {0};
      eval_fp(node, &fval);
      return emit_const_float(node->ty, &fval);
    }
    if (is_ptr(node->ty)) {
      int r = new_tid();
      if (node->num.val == 0) {
        sb_printf(&fc->body_sb, "    %%t%d = const.ptr null\n", r);
      } else {
        const char *pit = pir_ptr_int_ty();
        uint64_t pval = is_ip16_pir_target() ? (uint16_t)node->num.val
                      : is_ilp32_pir_target() ? (uint32_t)node->num.val : (uint64_t)node->num.val;
        sb_printf(&fc->body_sb, "    %%t%d = inttoptr.ptr 0x%" PRIx64 ": %s\n", r, pval, pit);
      }
      PirVal v = {r, "ptr"};
      return v;
    }
    if (node->ty->kind == TY_BITINT) {
      if (node->ty->bit_cnt <= 64) {
        uint64_t val = node->num.bitint_data ? node->num.bitint_data->as64 : (uint64_t)node->num.val;
        return emit_const_int(pir_scalar_ty_name(node->ty), val);
      }
      int slot = emit_entry_alloca(node->ty->size, node->ty->align);
      int32_t cnt = (int32_t)((node->ty->bit_cnt + 63) / 64);
      int32_t total_q = (int32_t)((node->ty->size + 7) / 8);
      int p = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%loc_%d\n", p, slot);
      uint64_t last_w = 0;
      for (int32_t i = 0; i < total_q; i++) {
        uint64_t w;
        if (i < cnt) {
          w = node->num.bitint_data ? (&node->num.bitint_data->as64)[i]
                                    : (i == 0 ? (uint64_t)node->num.val : 0);
          last_w = w;
        } else {
          w = (!node->ty->is_unsigned && ((int64_t)last_w < 0)) ? ~UINT64_C(0) : 0;
        }
        int64_t limb_off = pir_tinfo.is_big_endian ? (int64_t)(total_q - 1 - i) * 8 : (int64_t)i * 8;
        PirVal cp = emit_ptr_add_imm((PirVal){p, "ptr"}, limb_off);
        PirVal cw = emit_const_int("i64", w);
        sb_printf(&fc->body_sb, "    store.i64 %%t%d, %%t%d, align 8\n", cw.id, cp.id);
      }
      PirVal v = {p, "ptr"};
      return v;
    }
    if (node->ty->kind == TY_INT128) {
      int r = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = %s.i128 0x%" PRIx64 ": i64\n",
                r, node->ty->is_unsigned ? "zext" : "sext", (uint64_t)node->num.val);
      PirVal v = {r, "i128"};
      return v;
    }
    return emit_const_int(pir_scalar_ty_name(node->ty), (uint64_t)node->num.val);
  }

  case ND_COMPLEX: {
    PirVal re = gen_expr(node->m.lhs);
    PirVal im = gen_expr(node->m.rhs);
    return emit_complex_pack(re, im, node->ty);
  }

  case ND_REAL:
  case ND_IMAG: {
    PirVal lv = gen_expr(node->m.lhs);
    if (is_complex(node->m.lhs->ty)) {
      PirVal re, im;
      emit_complex_load(lv, node->m.lhs->ty, effective_lval_align(node->m.lhs), &re, &im);
      return node->kind == ND_REAL ? re : im;
    }
    if (node->kind == ND_REAL)
      return lv;
    if (is_flonum(node->ty)) {
      FPVal zero = {0};
      return emit_const_float(node->ty, &zero);
    }
    return emit_const_int(pir_scalar_ty_name(node->ty), 0);
  }

  case ND_POS:
    return gen_expr(node->m.lhs);

  case ND_NEG: {
    if (is_bitint_mem(node->ty))
      error_tok(node->tok, "wide _BitInt(>64) arithmetic is not yet supported in PIR backend");
    PirVal lv = gen_expr(node->m.lhs);
    ensure_open_block();
    if (is_complex(node->ty)) {
      PirVal re, im;
      emit_complex_load(lv, node->ty, effective_lval_align(node->m.lhs), &re, &im);
      int r0 = new_tid();
      int r1 = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = fneg.%s %%t%d\n", r0, re.ty, re.id);
      sb_printf(&fc->body_sb, "    %%t%d = fneg.%s %%t%d\n", r1, im.ty, im.id);
      return emit_complex_pack((PirVal){r0, re.ty}, (PirVal){r1, im.ty}, node->ty);
    }
    int r = new_tid();
    if (is_flonum(node->ty)) {
      sb_printf(&fc->body_sb, "    %%t%d = fneg.%s %%t%d\n", r, lv.ty, lv.id);
    } else {
      sb_printf(&fc->body_sb, "    %%t%d = sub.%s 0, %%t%d\n", r, lv.ty, lv.id);
    }
    PirVal v = {r, lv.ty};
    return emit_bitint_norm(v, node->ty);
  }

  case ND_BITNOT: {
    if (is_bitint_mem(node->ty))
      error_tok(node->tok, "wide _BitInt(>64) arithmetic is not yet supported in PIR backend");
    PirVal lv = gen_expr(node->m.lhs);
    ensure_open_block();
    int r = new_tid();
    sb_printf(&fc->body_sb, "    %%t%d = xor.%s %%t%d, -1\n", r, lv.ty, lv.id);
    PirVal v = {r, lv.ty};
    return emit_bitint_norm(v, node->ty);
  }

  case ND_NOT: {
    if (is_bitint_mem(node->m.lhs->ty))
      error_tok(node->tok, "wide _BitInt(>64) boolean conversion is not yet supported in PIR backend");
    PirVal lv = gen_expr(node->m.lhs);
    PirVal b = emit_to_bool_i8_al(lv, node->m.lhs->ty, effective_lval_align(node->m.lhs));
    int inv = new_tid();
    int r = new_tid();
    const char *it = pir_scalar_ty_name(ty_int);
    sb_printf(&fc->body_sb, "    %%t%d = cmp_eq.i8 %%t%d, 0\n", inv, b.id);
    sb_printf(&fc->body_sb, "    %%t%d = zext.%s %%t%d\n", r, it, inv);
    PirVal v = {r, it};
    return v;
  }

  case ND_VAR: {
    LocalInfo *li = NULL;
    if (is_direct_scalar_local(node, &li))
      return emit_load_local_slot(li, node->ty);
    PirVal a = gen_addr(node);
    return emit_load_node(node, a);
  }
  case ND_MEMBER: {
    PirVal a = gen_addr(node);
    return emit_load_node(node, a);
  }

  case ND_DEREF: {
    PirVal a = gen_expr(node->m.lhs);
    return emit_load_node(node, a);
  }

  case ND_ADDR:
    return gen_addr(node->m.lhs);

  case ND_ASSIGN: {
    LocalInfo *li = NULL;
    if (is_direct_scalar_local(node->m.lhs, &li)) {
      PirVal rhs = gen_expr(node->m.rhs);
      if (strcmp(rhs.ty, pir_scalar_ty_name(node->m.lhs->ty)) != 0)
        rhs = emit_cast_val(rhs, node->m.rhs->ty, node->m.lhs->ty);
      emit_store_local_slot(rhs, li, node->m.lhs->ty);
      return rhs;
    }
    PirVal addr = gen_addr(node->m.lhs);
    PirVal rhs = gen_expr(node->m.rhs);
    if (!is_mem_val_ty(node->m.lhs->ty) && node->m.lhs->ty->kind != TY_ARRAY &&
        strcmp(rhs.ty, pir_scalar_ty_name(node->m.lhs->ty)) != 0)
      rhs = emit_cast_val_al(rhs, node->m.rhs->ty, node->m.lhs->ty, effective_lval_align(node->m.rhs));
    return emit_store_node(node->m.lhs, rhs, addr, node->m.rhs);
  }

  case ND_ARITH_ASSIGN: {
    LocalInfo *li = NULL;
    if (is_direct_scalar_local(node->m.lhs, &li)) {
      PirVal old = emit_load_local_slot(li, node->m.lhs->ty);
      PirVal nv = gen_expr_with_null_lhs(node->arith_kind, node->m.lhs, node->m.lhs->ty, node->m.rhs, old);
      emit_store_local_slot(nv, li, node->m.lhs->ty);
      return nv;
    }
    PirVal addr = gen_addr(node->m.lhs);
    PirVal old = emit_load_node(node->m.lhs, addr);
    PirVal nv = gen_expr_with_null_lhs(node->arith_kind, node->m.lhs, node->m.lhs->ty, node->m.rhs, old);
    return emit_store_node(node->m.lhs, nv, addr, NULL);
  }

  case ND_POST_INCDEC: {
    LocalInfo *li = NULL;
    if (is_direct_scalar_local(node->m.lhs, &li)) {
      PirVal old = emit_load_local_slot(li, node->m.lhs->ty);
      PirVal nv = gen_expr_with_null_lhs(ND_ADD, node->m.lhs, node->m.lhs->ty, node->m.rhs, old);
      emit_store_local_slot(nv, li, node->m.lhs->ty);
      return old;
    }
    PirVal addr = gen_addr(node->m.lhs);
    PirVal old = emit_load_node(node->m.lhs, addr);
    PirVal nv = gen_expr_with_null_lhs(ND_ADD, node->m.lhs, node->m.lhs->ty, node->m.rhs, old);
    emit_store_node(node->m.lhs, nv, addr, NULL);
    return old;
  }

  case ND_CKD_ARITH:
    return gen_ckd_arith(node);

  case ND_COMMA:
  case ND_CHAIN:
    gen_expr(node->m.lhs);
    return gen_expr(node->m.rhs);

  case ND_CAST: {
    PirVal lv = gen_expr(node->m.lhs);
    return emit_cast_val_al(lv, node->m.lhs->ty, node->ty, effective_lval_align(node->m.lhs));
  }

  case ND_INIT_SEQ: {
    LocalInfo *li = register_local(node->m.var, false);
    ensure_open_block();
    int32_t al = li->align > 0 ? li->align : 1;
    int32_t p2 = align_floor_pow2(al);
    /* Skip zero-fill memset if the init sequence is a single full-object copy
     * from a zero-padded anonymous constant global (INIT_NUM_SEQ / INIT_STR_ARRAY). */
    bool full_ro_copy = false;
    if (node->m.lhs && !node->m.lhs->next && node->m.lhs->kind == ND_ASSIGN &&
        node->m.lhs->m.lhs && node->m.lhs->m.lhs->kind == ND_VAR &&
        node->m.lhs->m.lhs->m.var == node->m.var &&
        node->m.lhs->m.lhs->ty->size == node->m.var->ty->size &&
        node->m.lhs->m.rhs && node->m.lhs->m.rhs->kind == ND_VAR &&
        node->m.lhs->m.rhs->m.var->is_string_lit &&
        node->m.lhs->m.rhs->ty->size == node->m.var->ty->size &&
        !(get_elem(node->m.var->ty)->qual & Q_VOLATILE)) {
      full_ro_copy = true;
    }
    if (!full_ro_copy && node->m.var->ty->size > 0) {
      if (get_elem(node->m.var->ty)->qual & Q_VOLATILE) {
        emit_volatile_mem_chunks(emit_loc_ptr(li->slot_id), pir_void_val(), true,
                                 node->m.var->ty->size, p2, false, true);
      } else {
        sb_printf(&fc->body_sb, "    memset %%loc_%d, 0, %" PRIi64 ", align %d\n",
                  li->slot_id, node->m.var->ty->size, p2);
      }
    }
    Obj *saved_init_var = fc->init_seq_var;
    fc->init_seq_var = node->m.var;
    for (Node *n = node->m.lhs; n; n = n->next)
      gen_expr(n);
    fc->init_seq_var = saved_init_var;
    return pir_void_val();
  }

  case ND_COND: {
    int b_then = new_bid();
    int b_else = new_bid();
    int b_end = new_bid();
    PirVal cv = gen_expr(node->ctrl.cond);
    PirVal cb = emit_to_bool_i8_al(cv, node->ctrl.cond->ty, effective_lval_align(node->ctrl.cond));
    sb_printf(&fc->body_sb, "    br %%t%d, cond_t_%d, cond_e_%d\n", cb.id, b_then, b_else);
    fc->terminated = true;

    bool is_void = (node->ty->kind == TY_VOID) || (is_agg_ty(node->ty) && node->ty->size == 0);
    const char *rty = is_void ? "void" : pir_scalar_ty_name(node->ty);

    sb_printf(&fc->body_sb, "\ncond_t_%d:\n", b_then);
    fc->terminated = false;
    PirVal tv = gen_expr(node->ctrl.then);
    if (!fc->terminated) {
      if (is_void)
        sb_printf(&fc->body_sb, "    jmp cond_end_%d\n", b_end);
      else
        sb_printf(&fc->body_sb, "    jmp cond_end_%d(%%t%d)\n", b_end, tv.id);
      fc->terminated = true;
    }

    sb_printf(&fc->body_sb, "\ncond_e_%d:\n", b_else);
    fc->terminated = false;
    PirVal ev = gen_expr(node->ctrl.els);
    if (!fc->terminated) {
      if (is_void)
        sb_printf(&fc->body_sb, "    jmp cond_end_%d\n", b_end);
      else
        sb_printf(&fc->body_sb, "    jmp cond_end_%d(%%t%d)\n", b_end, ev.id);
      fc->terminated = true;
    }

    if (is_void) {
      sb_printf(&fc->body_sb, "\ncond_end_%d:\n", b_end);
      fc->terminated = false;
      return pir_void_val();
    }
    int res = new_tid();
    sb_printf(&fc->body_sb, "\ncond_end_%d (%%t%d: %s):\n", b_end, res, rty);
    fc->terminated = false;
    PirVal v = {res, rty};
    return v;
  }

  case ND_LOGAND: {
    int b_rhs = new_bid();
    int b_end = new_bid();
    PirVal lv = gen_expr(node->m.lhs);
    PirVal lb = emit_to_bool_i8_al(lv, node->m.lhs->ty, effective_lval_align(node->m.lhs));
    sb_printf(&fc->body_sb, "    br %%t%d, land_r_%d, land_end_%d(0)\n", lb.id, b_rhs, b_end);
    fc->terminated = true;

    sb_printf(&fc->body_sb, "\nland_r_%d:\n", b_rhs);
    fc->terminated = false;
    PirVal rv = gen_expr(node->m.rhs);
    PirVal rb = emit_to_bool_i8_al(rv, node->m.rhs->ty, effective_lval_align(node->m.rhs));
    if (!fc->terminated) {
      sb_printf(&fc->body_sb, "    jmp land_end_%d(%%t%d)\n", b_end, rb.id);
      fc->terminated = true;
    }

    int bi = new_tid();
    int res = new_tid();
    const char *it = pir_scalar_ty_name(ty_int);
    sb_printf(&fc->body_sb, "\nland_end_%d (%%t%d: i8):\n", b_end, bi);
    fc->terminated = false;
    sb_printf(&fc->body_sb, "    %%t%d = zext.%s %%t%d\n", res, it, bi);
    PirVal v = {res, it};
    return v;
  }

  case ND_LOGOR: {
    int b_rhs = new_bid();
    int b_end = new_bid();
    PirVal lv = gen_expr(node->m.lhs);
    PirVal lb = emit_to_bool_i8_al(lv, node->m.lhs->ty, effective_lval_align(node->m.lhs));
    sb_printf(&fc->body_sb, "    br %%t%d, lor_end_%d(1), lor_r_%d\n", lb.id, b_end, b_rhs);
    fc->terminated = true;

    sb_printf(&fc->body_sb, "\nlor_r_%d:\n", b_rhs);
    fc->terminated = false;
    PirVal rv = gen_expr(node->m.rhs);
    PirVal rb = emit_to_bool_i8_al(rv, node->m.rhs->ty, effective_lval_align(node->m.rhs));
    if (!fc->terminated) {
      sb_printf(&fc->body_sb, "    jmp lor_end_%d(%%t%d)\n", b_end, rb.id);
      fc->terminated = true;
    }

    int bi = new_tid();
    int res = new_tid();
    const char *it = pir_scalar_ty_name(ty_int);
    sb_printf(&fc->body_sb, "\nlor_end_%d (%%t%d: i8):\n", b_end, bi);
    fc->terminated = false;
    sb_printf(&fc->body_sb, "    %%t%d = zext.%s %%t%d\n", res, it, bi);
    PirVal v = {res, it};
    return v;
  }

  case ND_STMT_EXPR: {
    name_labels(node->blk.local_labels);
    for (Node *n = node->blk.body; n != node->blk.result; n = n->next)
      gen_stmt(n);
    PirVal res = pir_void_val();
    if (node->blk.result)
      res = gen_expr(node->blk.result->m.lhs);
    gen_defr(node);
    return res;
  }

  case ND_FUNCALL:
    return gen_funcall(node);

  case ND_ALLOCA:
  case ND_ALLOCA_ZINIT: {
    const char *pit = pir_ptr_int_ty();
    int psz = pir_ptr_size();
    int pal = pir_ptr_align();
    PirVal sz = gen_expr(node->m.lhs);
    if (strcmp(sz.ty, pit) != 0)
      sz = emit_cast_val(sz, node->m.lhs->ty, ty_size_t);
    ensure_open_block();
    int32_t al = is_ip16_pir_target() ? pal : 16;
    if (node->m.var) {
      if (node->m.var->alt_align > al)
        al = node->m.var->alt_align;
      Type *et = node->m.var->ty;
      while (et) {
        if (et->align > al)
          al = et->align;
        if (et->kind == TY_VLA || et->kind == TY_ARRAY)
          et = et->base;
        else
          break;
      }
    }
    int32_t p2 = clamp_stack_align(al);
    if (!is_ip16_pir_target() && p2 < 16)
      p2 = 16;
    if (fc->fn->dealloc_vla && node->m.var && node->m.var->vptr) {
      LocalInfo *li = register_local(node->m.var->vptr, false);
      if (li->vla_save_slot < 0)
        li->vla_save_slot = emit_entry_scalar_alloca("ptr", psz, pal);
      int sp = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = stacksave\n", sp);
      sb_printf(&fc->body_sb, "    store.ptr %%t%d, %%loc_%d, align %d\n", sp, li->vla_save_slot, pal);
    }
    int r = new_tid();
    if (p2 > 16) {
      int extra = new_tid();
      int raw = new_tid();
      char raw_buf[32], dst_buf[32];
      snprintf(raw_buf, sizeof(raw_buf), "%%t%d", raw);
      snprintf(dst_buf, sizeof(dst_buf), "%%t%d", r);
      sb_printf(&fc->body_sb, "    %%t%d = add.%s %%t%d, %d\n", extra, pit, sz.id, p2 - 1);
      sb_printf(&fc->body_sb, "    %s = alloca_dyn %%t%d, align 16\n", raw_buf, extra);
      emit_align_ptr_up(&fc->body_sb, dst_buf, raw_buf, "vla", r, p2);
    } else {
      sb_printf(&fc->body_sb, "    %%t%d = alloca_dyn %%t%d, align %d\n", r, sz.id, p2);
    }
    if (node->kind == ND_ALLOCA_ZINIT) {
      sb_printf(&fc->body_sb, "    memset %%t%d, 0, %%t%d, align %d\n", r, sz.id, p2);
    }
    if (node->m.var && node->m.var->vptr) {
      LocalInfo *li = register_local(node->m.var->vptr, false);
      sb_printf(&fc->body_sb, "    store.ptr %%t%d, %%loc_%d, align %d\n", r, li->slot_id, pal);
    }
    PirVal v = {r, "ptr"};
    return v;
  }

  case ND_THREAD_FENCE:
    if (node->mem_order == 1)
      return pir_void_val();
    sb_printf(&fc->body_sb, "    fence [%s]\n", pir_order_str(node->mem_order, true, true));
    return pir_void_val();

  case ND_ATOMIC_RMW: {
    PirVal addr = gen_expr(node->m.lhs);
    PirVal val = gen_expr(node->m.rhs);
    Type *ty = node->ty;
    const char *it = pir_scalar_ty_name(ty);
    int64_t sz = ty->size > 0 ? ty->size : (pir_ty_bits(it) / 8);
    const char *rmw_name = node->arith_kind == ND_ADD ? "add"
                         : node->arith_kind == ND_SUB ? "sub"
                         : node->arith_kind == ND_BITAND ? "and"
                         : node->arith_kind == ND_BITOR ? "or"
                         : node->arith_kind == ND_BITXOR ? "xor" : "nand";
    const char *ord_s = pir_order_str(node->mem_order, true, true);
    bool aligned = is_known_aligned_atomic_ptr(node->m.lhs, sz);
    ensure_open_block();

    int old_id;
    if (sz > 1 && !aligned) {
      AtomicAlignBlocks ab = emit_atomic_align_begin(addr, sz, "rmw");
      int rf = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = atomic_rmw.%s.%s %%t%d, %%t%d [%s]\n",
                rf, rmw_name, it, addr.id, val.id, ord_s);
      emit_atomic_align_slow(&ab, "rmw", rf);
      need_atomic_lock_helpers = true;
      int lp = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = call @__pir_atomic_lock(%%t%d)\n", lp, addr.id);
      int b64 = emit_load_bytes(addr, (int32_t)sz, "", pir_tinfo.is_big_endian);
      int rs = b64;
      if (sz < 8) {
        rs = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = trunc.%s %%t%d\n", rs, it, b64);
      }
      int nv = new_tid();
      if (node->arith_kind == ND_BITNOT) {
        int a1 = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = and.%s %%t%d, %%t%d\n", a1, it, rs, val.id);
        sb_printf(&fc->body_sb, "    %%t%d = xor.%s %%t%d, -1\n", nv, it, a1);
      } else {
        sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", nv, rmw_name, it, rs, val.id);
      }
      int nv64 = nv;
      if (sz < 8) {
        nv64 = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = zext.i64 %%t%d\n", nv64, nv);
      }
      emit_store_bytes(addr, nv64, (int32_t)sz, "", pir_tinfo.is_big_endian);
      int c0 = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = const.i32 0\n", c0);
      sb_printf(&fc->body_sb, "    atomic_store.i32 %%t%d, %%t%d [release]\n", c0, lp);
      old_id = new_tid();
      emit_atomic_align_end(&ab, "rmw", rs, old_id, it);
    } else {
      old_id = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = atomic_rmw.%s.%s %%t%d, %%t%d [%s]\n",
                old_id, rmw_name, it, addr.id, val.id, ord_s);
    }

    if (node->no_label)
      return (PirVal){old_id, it};
    int res_id = new_tid();
    if (node->arith_kind == ND_BITNOT) {
      int a1 = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = and.%s %%t%d, %%t%d\n", a1, it, old_id, val.id);
      sb_printf(&fc->body_sb, "    %%t%d = xor.%s %%t%d, -1\n", res_id, it, a1);
    } else {
      sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", res_id, rmw_name, it, old_id, val.id);
    }
    return (PirVal){res_id, it};
  }

  case ND_EXCH: {
    PirVal addr = gen_expr(node->m.lhs);
    PirVal val = gen_expr(node->m.rhs);
    Type *ty = node->ty;
    Type *atom_ty = (node->m.lhs->ty && node->m.lhs->ty->base) ? node->m.lhs->ty->base : ty;
    ensure_open_block();
    if (is_mem_val_ty(atom_ty)) {
      int64_t rhs_sz = node->m.rhs->ty->size;
      PirVal src_ptr = val;
      int32_t p2 = effective_lval_align(node->m.rhs);
      if (rhs_sz > 0 && rhs_sz < atom_ty->size) {
        int32_t stage_al = atom_ty->align > 0 ? atom_ty->align : 1;
        src_ptr = emit_stage_padded_atomic_src(val, rhs_sz, atom_ty->size, stage_al);
        p2 = align_floor_pow2(stage_al);
      }
      return emit_atomic_mem_op(AT_EXCH, addr, src_ptr, p2, atom_ty);
    }
    const char *pt = is_flonum(ty) ? ((ty->kind == TY_FLOAT) ? "f32" : "f64") : pir_scalar_ty_name(ty);
    int64_t sz = ty->size > 0 ? ty->size : (pir_ty_bits(pt) / 8);
    int r = emit_atomic_scalar_op(AT_EXCH, addr, val.id, pt, sz, node->mem_order,
                                  is_known_aligned_atomic_ptr(node->m.lhs, sz));
    PirVal v = {r, pt};
    return is_flonum(ty) ? v : emit_bitint_norm(v, node->ty);
  }

  case ND_CAS: {
    PirVal addr = gen_expr(node->cas.addr);
    PirVal old_ptr = gen_expr(node->cas.old_val);
    PirVal new_v = gen_expr(node->cas.new_val);
    Type *ty = node->cas.addr->ty->base;
    ensure_open_block();

    bool is_agg_cas = is_mem_val_ty(ty);
    bool is_fp = is_flonum(ty);
    const char *it = is_agg_cas ? atomic_int_ty_for_size(ty->size)
                   : is_fp ? ((ty->kind == TY_FLOAT) ? "i32" : "i64")
                   : pir_scalar_ty_name(ty);
    int64_t old_sz = (is_agg_cas && node->cas.old_val->ty->base)
                     ? node->cas.old_val->ty->base->size : ty->size;
    int64_t new_sz = is_agg_cas ? node->cas.new_val->ty->size : ty->size;
    bool pad_old = is_agg_cas && old_sz > 0 && old_sz < ty->size;
    bool pad_new = is_agg_cas && new_sz > 0 && new_sz < ty->size;
    int32_t stage_al = ty->align > 0 ? ty->align : 1;
    PirVal eff_old = pad_old ? emit_stage_padded_atomic_src(old_ptr, old_sz, ty->size, stage_al)
                             : old_ptr;
    PirVal eff_new = pad_new ? emit_stage_padded_atomic_src(new_v, new_sz, ty->size, stage_al)
                             : new_v;

    if (is_agg_cas && !it) {
      int ok;
      if (ty->size > 0) {
        int b_done = pad_old ? new_bid() : -1;
        ok = emit_cas_lock_call(addr, old_ptr, eff_old, eff_new, ty->size,
                                pad_old, old_sz, "cas_ok", b_done, false);
        if (pad_old) {
          sb_printf(&fc->body_sb, "\ncas_ok_%d:\n", b_done);
          fc->terminated = false;
        }
      } else {
        need_atomic_lock_helpers = true;
        ok = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = const.i8 1\n", ok);
      }
      PirVal v = {ok, "i8"};
      return v;
    }
    if (!it)
      it = "i64";
    int32_t old_al = pad_old ? stage_al
                   : effective_ptr_target_align(
                       node->cas.old_val,
                       is_agg_cas ? node->cas.old_val->ty->base->align : pir_scalar_align(ty));
    int32_t p2_old = align_floor_pow2(old_al);

    int64_t cas_sz = ty->size > 0 ? ty->size : (pir_ty_bits(it) / 8);
    if (cas_sz > 1 && cas_sz <= 16 && !is_known_aligned_atomic_ptr(node->cas.addr, cas_sz)) {
      AtomicAlignBlocks ab = emit_atomic_align_begin(addr, cas_sz, "cas");
      (void)emit_cas_inline_attempt(addr, old_ptr, eff_old, eff_new, node->cas.new_val,
                                    it, is_agg_cas, is_fp, pad_old, pad_new, old_sz,
                                    stage_al, p2_old, "cas_merge", ab.b_done, true, node->mem_order);
      sb_printf(&fc->body_sb, "\ncas_slow_%d:\n", ab.b_slow);
      fc->terminated = false;
      PirVal des_p = eff_new;
      if (!is_agg_cas) {
        const char *st_pt = is_fp ? ((ty->kind == TY_FLOAT) ? "f32" : "f64") : it;
        des_p = emit_loc_ptr(emit_entry_scalar_alloca(st_pt, cas_sz, (int32_t)cas_sz));
        sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %" PRIi64 "\n",
                  st_pt, eff_new.id, des_p.id, cas_sz);
      }
      (void)emit_cas_lock_call(addr, old_ptr, eff_old, des_p, cas_sz,
                               pad_old, old_sz, "cas_merge", ab.b_done, true);
      int ok = new_tid();
      sb_printf(&fc->body_sb, "\ncas_merge_%d (%%t%d: i8):\n", ab.b_done, ok);
      fc->terminated = false;
      PirVal v = {ok, "i8"};
      return v;
    }

    int b_done = new_bid();
    int ok = emit_cas_inline_attempt(addr, old_ptr, eff_old, eff_new, node->cas.new_val,
                                     it, is_agg_cas, is_fp, pad_old, pad_new, old_sz,
                                     stage_al, p2_old, "cas_ok", b_done, false, node->mem_order);
    sb_printf(&fc->body_sb, "\ncas_ok_%d:\n", b_done);
    fc->terminated = false;
    PirVal v = {ok, "i8"};
    return v;
  }

  case ND_VA_START: {
    PirVal ap_ptr = is_decayed_va_list_param(node->m.lhs->ty)
                    ? gen_expr(node->m.lhs)
                    : gen_addr(node->m.lhs);
    sb_printf(&fc->body_sb, "    va_start %%t%d\n", ap_ptr.id);
    return pir_void_val();
  }

  case ND_VA_COPY: {
    PirVal dst_ptr = is_decayed_va_list_param(node->m.lhs->ty)
                     ? gen_expr(node->m.lhs)
                     : gen_addr(node->m.lhs);
    PirVal src_ptr = is_decayed_va_list_param(node->m.rhs->ty)
                     ? gen_expr(node->m.rhs)
                     : gen_addr(node->m.rhs);
    sb_printf(&fc->body_sb, "    va_copy %%t%d, %%t%d\n", dst_ptr.id, src_ptr.id);
    return pir_void_val();
  }

  case ND_VA_ARG: {
    /* ND_VA_ARG has type `T*` (wrapped by an outer ND_DEREF in parse.c).
     * Allocate a local buffer for T, fill it via va_arg / va_arg_buf, return ptr. */
    PirVal ap_ptr = is_decayed_va_list_param(node->m.lhs->ty)
                    ? gen_expr(node->m.lhs)
                    : gen_addr(node->m.lhs);
    Type *ty = node->ty->base;
    ensure_open_block();
    if (is_mem_val_ty(ty)) {
      int slot = emit_entry_alloca(ty->size > 0 ? ty->size : 1, ty->align);
      int p = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%loc_%d\n", p, slot);
      if (ty->size > 0) {
        sb_printf(&fc->body_sb, "    va_arg_buf @%s, %%t%d, %%t%d\n",
                  get_pir_agg_type_name(ty), p, ap_ptr.id);
      }
      PirVal v = {p, "ptr"};
      return v;
    } else {
      const char *pt = pir_scalar_ty_name(ty);
      int32_t al = pir_scalar_align(ty);
      int slot = emit_entry_scalar_alloca(pt, ty->size > 0 ? ty->size : al, al);
      int val = new_tid();
      int p = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = va_arg.%s %%t%d\n", val, pt, ap_ptr.id);
      sb_printf(&fc->body_sb, "    %%t%d = copy.ptr %%loc_%d\n", p, slot);
      sb_printf(&fc->body_sb, "    store.%s %%t%d, %%t%d, align %d\n", pt, val, p, al);
      PirVal v = {p, "ptr"};
      return v;
    }
  }

  case ND_ADD:
  case ND_SUB:
  case ND_MUL:
  case ND_DIV:
  case ND_REM:
  case ND_BITAND:
  case ND_BITOR:
  case ND_BITXOR:
  case ND_SHL:
  case ND_SHR:
  case ND_SAR:
  case ND_EQ:
  case ND_NE:
  case ND_LT:
  case ND_LE:
  case ND_GT:
  case ND_GE: {
    if (is_bitint_mem(node->ty) || is_bitint_mem(node->m.lhs->ty) ||
        is_bitint_mem(node->m.rhs->ty))
      error_tok(node->tok, "wide _BitInt(>64) arithmetic/comparison is not yet supported in PIR backend");

    /* ISO C99 FP_CONTRACT ON: tag single-expression a*b +/- c and c +/- a*b with [contract]
     * so middle-end pir_opt_fma_contract performs target-aware and latency-aware contraction. */
    if (!node->no_fp_contract &&
        (node->kind == ND_ADD || node->kind == ND_SUB) &&
        is_flonum(node->ty) && !is_complex(node->ty) &&
        (node->ty->kind == TY_FLOAT || node->ty->kind == TY_DOUBLE)) {
      bool lhs_mul = (node->m.lhs->kind == ND_MUL && !node->m.lhs->no_fp_contract &&
                      node->m.lhs->ty->kind == node->ty->kind);
      bool rhs_mul = (node->m.rhs->kind == ND_MUL && !node->m.rhs->no_fp_contract &&
                      node->m.rhs->ty->kind == node->ty->kind);
      if (lhs_mul || rhs_mul) {
        const char *fl = opt_fast_math ? " [fast, contract]" : " [contract]";
        PirVal clv, crv;
        if (lhs_mul) {
          PirVal la = gen_expr(node->m.lhs->m.lhs);
          PirVal lb = gen_expr(node->m.lhs->m.rhs);
          ensure_open_block();
          int lm = new_tid();
          sb_printf(&fc->body_sb, "    %%t%d = fmul.%s %%t%d, %%t%d%s\n",
                    lm, la.ty, la.id, lb.id, fl);
          clv = (PirVal){lm, la.ty};
        } else {
          clv = gen_expr(node->m.lhs);
        }
        if (rhs_mul) {
          PirVal ra = gen_expr(node->m.rhs->m.lhs);
          PirVal rb = gen_expr(node->m.rhs->m.rhs);
          ensure_open_block();
          int rm = new_tid();
          sb_printf(&fc->body_sb, "    %%t%d = fmul.%s %%t%d, %%t%d%s\n",
                    rm, ra.ty, ra.id, rb.id, fl);
          crv = (PirVal){rm, ra.ty};
        } else {
          crv = gen_expr(node->m.rhs);
        }
        ensure_open_block();
        const char *op = (node->kind == ND_ADD) ? "fadd" : "fsub";
        int r = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d%s\n",
                  r, op, clv.ty, clv.id, crv.id, fl);
        PirVal v = {r, clv.ty};
        return v;
      }
    }

    PirVal lv = gen_expr(node->m.lhs);
    PirVal rv = gen_expr(node->m.rhs);
    ensure_open_block();

    Type *lty = node->m.lhs->ty;
    Type *rty = node->m.rhs->ty;

    /* Pointer arithmetic (C99/C17 §6.5.6p8: in-bounds within array or one-past-end) */
    const char *pit = pir_ptr_int_ty();
    const char *ib = opt_fwrapv ? "" : " [inbounds]";
    if (node->kind == ND_ADD && (is_ptr(lty) || is_decay_ty(lty))) {
      if (strcmp(rv.ty, pit) != 0)
        rv = emit_cast_val(rv, rty, ty_ptrdiff_t);
      int r = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = ptr_add.%s %%t%d, %%t%d%s\n", r, pit, lv.id, rv.id, ib);
      PirVal v = {r, "ptr"};
      return v;
    }
    if (node->kind == ND_ADD && (is_ptr(rty) || is_decay_ty(rty))) {
      if (strcmp(lv.ty, pit) != 0)
        lv = emit_cast_val(lv, lty, ty_ptrdiff_t);
      int r = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = ptr_add.%s %%t%d, %%t%d%s\n", r, pit, rv.id, lv.id, ib);
      PirVal v = {r, "ptr"};
      return v;
    }
    if (node->kind == ND_SUB && (is_ptr(lty) || is_decay_ty(lty))) {
      if (is_ptr(rty) || is_decay_ty(rty)) {
        int a = new_tid();
        int b = new_tid();
        int r = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = ptrtoint.%s %%t%d\n", a, pit, lv.id);
        sb_printf(&fc->body_sb, "    %%t%d = ptrtoint.%s %%t%d\n", b, pit, rv.id);
        sb_printf(&fc->body_sb, "    %%t%d = sub.%s %%t%d, %%t%d\n", r, pit, a, b);
        PirVal v = {r, pit};
        return v;
      }
      if (strcmp(rv.ty, pit) != 0)
        rv = emit_cast_val(rv, rty, ty_ptrdiff_t);
      int neg = new_tid();
      int r = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = sub.%s 0, %%t%d\n", neg, pit, rv.id);
      sb_printf(&fc->body_sb, "    %%t%d = ptr_add.%s %%t%d, %%t%d%s\n", r, pit, lv.id, neg, ib);
      PirVal v = {r, "ptr"};
      return v;
    }

    /* Comparisons */
    if (node->kind >= ND_EQ && node->kind <= ND_GE) {
      if (is_complex(lty)) {
        PirVal ar, ai, br, bi;
        emit_complex_load(lv, lty, effective_lval_align(node->m.lhs), &ar, &ai);
        emit_complex_load(rv, rty, effective_lval_align(node->m.rhs), &br, &bi);
        int c1 = new_tid();
        int c2 = new_tid();
        int comb = new_tid();
        int res = new_tid();
        if (node->kind == ND_EQ) {
          sb_printf(&fc->body_sb, "    %%t%d = fcmp_oeq.%s %%t%d, %%t%d\n", c1, ar.ty, ar.id, br.id);
          sb_printf(&fc->body_sb, "    %%t%d = fcmp_oeq.%s %%t%d, %%t%d\n", c2, ai.ty, ai.id, bi.id);
          sb_printf(&fc->body_sb, "    %%t%d = and.i8 %%t%d, %%t%d\n", comb, c1, c2);
        } else {
          sb_printf(&fc->body_sb, "    %%t%d = fcmp_une.%s %%t%d, %%t%d\n", c1, ar.ty, ar.id, br.id);
          sb_printf(&fc->body_sb, "    %%t%d = fcmp_une.%s %%t%d, %%t%d\n", c2, ai.ty, ai.id, bi.id);
          sb_printf(&fc->body_sb, "    %%t%d = or.i8 %%t%d, %%t%d\n", comb, c1, c2);
        }
        const char *it = pir_scalar_ty_name(ty_int);
        sb_printf(&fc->body_sb, "    %%t%d = zext.%s %%t%d\n", res, it, comb);
        PirVal v = {res, it};
        return v;
      }
      int cmp = new_tid();
      int res = new_tid();
      if (is_flonum(lty)) {
        const char *op = (node->kind == ND_EQ) ? "fcmp_oeq"
                       : (node->kind == ND_NE) ? "fcmp_une"
                       : (node->kind == ND_LT) ? "fcmp_olt"
                       : (node->kind == ND_LE) ? "fcmp_ole"
                       : (node->kind == ND_GT) ? "fcmp_ogt" : "fcmp_oge";
        sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", cmp, op, lv.ty, lv.id, rv.id);
      } else if (!strcmp(lv.ty, "ptr") || !strcmp(rv.ty, "ptr")) {
        if (strcmp(lv.ty, "ptr") != 0)
          lv = emit_cast_val(lv, lty, pointer_to(ty_void));
        if (strcmp(rv.ty, "ptr") != 0)
          rv = emit_cast_val(rv, rty, pointer_to(ty_void));
        const char *op = (node->kind == ND_EQ) ? "cmp_eq"
                       : (node->kind == ND_NE) ? "cmp_ne"
                       : (node->kind == ND_LT) ? "cmp_lt_u"
                       : (node->kind == ND_LE) ? "cmp_le_u"
                       : (node->kind == ND_GT) ? "cmp_gt_u" : "cmp_ge_u";
        sb_printf(&fc->body_sb, "    %%t%d = %s.ptr %%t%d, %%t%d\n", cmp, op, lv.id, rv.id);
      } else {
        if (strcmp(rv.ty, lv.ty) != 0)
          rv = emit_cast_val(rv, rty, lty);
        bool is_u = lty->is_unsigned || lty->kind == TY_BOOL;
        const char *op = (node->kind == ND_EQ) ? "cmp_eq"
                       : (node->kind == ND_NE) ? "cmp_ne"
                       : (node->kind == ND_LT) ? (is_u ? "cmp_lt_u" : "cmp_lt_s")
                       : (node->kind == ND_LE) ? (is_u ? "cmp_le_u" : "cmp_le_s")
                       : (node->kind == ND_GT) ? (is_u ? "cmp_gt_u" : "cmp_gt_s")
                                               : (is_u ? "cmp_ge_u" : "cmp_ge_s");
        sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", cmp, op, lv.ty, lv.id, rv.id);
      }
      const char *it = pir_scalar_ty_name(ty_int);
      sb_printf(&fc->body_sb, "    %%t%d = zext.%s %%t%d\n", res, it, cmp);
      PirVal v = {res, it};
      return v;
    }

    /* Complex floating-point arithmetic (incl. C99 §6.3.1.8 / Annex G.5.2 real/complex ops) */
    if (is_complex(node->ty)) {
      if (!is_complex(lty)) {
        /* real lv <op> complex rv */
        PirVal br, bi;
        int32_t r_al = effective_lval_align(node->m.rhs);
        emit_complex_load(rv, node->ty, r_al, &br, &bi);
        if (node->kind == ND_ADD) {
          int r0 = new_tid();
          sb_printf(&fc->body_sb, "    %%t%d = fadd.%s %%t%d, %%t%d\n", r0, br.ty, lv.id, br.id);
          return emit_complex_pack((PirVal){r0, br.ty}, bi, node->ty);
        }
        if (node->kind == ND_SUB) {
          int r0 = new_tid();
          int r1 = new_tid();
          sb_printf(&fc->body_sb, "    %%t%d = fsub.%s %%t%d, %%t%d\n", r0, br.ty, lv.id, br.id);
          sb_printf(&fc->body_sb, "    %%t%d = fneg.%s %%t%d\n", r1, bi.ty, bi.id);
          return emit_complex_pack((PirVal){r0, br.ty}, (PirVal){r1, bi.ty}, node->ty);
        }
        if (node->kind == ND_MUL) {
          int r0 = new_tid();
          int r1 = new_tid();
          sb_printf(&fc->body_sb, "    %%t%d = fmul.%s %%t%d, %%t%d\n", r0, br.ty, lv.id, br.id);
          sb_printf(&fc->body_sb, "    %%t%d = fmul.%s %%t%d, %%t%d\n", r1, bi.ty, lv.id, bi.id);
          return emit_complex_pack((PirVal){r0, br.ty}, (PirVal){r1, bi.ty}, node->ty);
        }
        /* real / complex -> __div*c3(lv, +0.0, br, bi) */
        FPVal zero = {0};
        PirVal z0 = emit_const_float(complex_elem_ty(node->ty), &zero);
        PirVal lpack = emit_complex_pack(lv, z0, node->ty);
        return emit_complex_muldiv(ND_DIV, lpack, node->ty->align, rv, r_al, node->ty);
      }
      if (!is_complex(rty)) {
        /* complex lv <op> real rv */
        PirVal ar, ai;
        emit_complex_load(lv, node->ty, effective_lval_align(node->m.lhs), &ar, &ai);
        if (node->kind == ND_ADD || node->kind == ND_SUB) {
          const char *op = (node->kind == ND_ADD) ? "fadd" : "fsub";
          int r0 = new_tid();
          sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", r0, op, ar.ty, ar.id, rv.id);
          return emit_complex_pack((PirVal){r0, ar.ty}, ai, node->ty);
        }
        const char *op = (node->kind == ND_MUL) ? "fmul" : "fdiv";
        int r0 = new_tid();
        int r1 = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", r0, op, ar.ty, ar.id, rv.id);
        sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", r1, op, ai.ty, ai.id, rv.id);
        return emit_complex_pack((PirVal){r0, ar.ty}, (PirVal){r1, ai.ty}, node->ty);
      }
      int32_t l_al = effective_lval_align(node->m.lhs);
      int32_t r_al = effective_lval_align(node->m.rhs);
      if (node->kind == ND_ADD || node->kind == ND_SUB) {
        PirVal ar, ai, br, bi;
        emit_complex_load(lv, node->ty, l_al, &ar, &ai);
        emit_complex_load(rv, node->ty, r_al, &br, &bi);
        const char *op = (node->kind == ND_ADD) ? "fadd" : "fsub";
        int r0 = new_tid();
        int r1 = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", r0, op, ar.ty, ar.id, br.id);
        sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d\n", r1, op, ai.ty, ai.id, bi.id);
        return emit_complex_pack((PirVal){r0, ar.ty}, (PirVal){r1, ai.ty}, node->ty);
      }
      return emit_complex_muldiv(node->kind, lv, l_al, rv, r_al, node->ty);
    }

    /* Floating-point arithmetic */
    if (is_flonum(node->ty)) {
      const char *op = (node->kind == ND_ADD) ? "fadd"
                     : (node->kind == ND_SUB) ? "fsub"
                     : (node->kind == ND_MUL) ? "fmul" : "fdiv";
      int r = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d%s\n",
                r, op, lv.ty, lv.id, rv.id, opt_fast_math ? " [fast]" : "");
      PirVal v = {r, lv.ty};
      return v;
    }

    /* Integer arithmetic, bitwise, and shifts */
    const char *pt = pir_scalar_ty_name(node->ty);
    if (strcmp(lv.ty, pt) != 0)
      lv = emit_cast_val(lv, lty, node->ty);
    if (strcmp(rv.ty, pt) != 0)
      rv = emit_cast_val(rv, rty, node->ty);

    const char *int_flag = (!opt_fwrapv && !node->ty->is_unsigned &&
                            node->ty->kind != TY_BITINT && node->ty->size >= 4)
                           ? " [unsafe_s]" : "";
    int r = new_tid();
    switch (node->kind) {
    case ND_ADD:
      sb_printf(&fc->body_sb, "    %%t%d = add.%s %%t%d, %%t%d%s\n", r, pt, lv.id, rv.id, int_flag);
      break;
    case ND_SUB:
      sb_printf(&fc->body_sb, "    %%t%d = sub.%s %%t%d, %%t%d%s\n", r, pt, lv.id, rv.id, int_flag);
      break;
    case ND_MUL:
      sb_printf(&fc->body_sb, "    %%t%d = mul.%s %%t%d, %%t%d%s\n", r, pt, lv.id, rv.id, int_flag);
      break;
    case ND_DIV: {
      /* C99 §6.5.6p9: pointer subtraction p1 - p2 is only defined when both
       * pointers refer to elements of the same array, so the byte difference
       * is always an exact multiple of sizeof(T). For power-of-2 element sizes,
       * an arithmetic right shift is exact and avoids signed-division rounding. */
      if (!node->ty->is_unsigned && node->ty->kind != TY_BITINT &&
          node->tok && node->tok->kind == TK_SUB) {
        Node *diff_sub = node->m.lhs;
        if (diff_sub && diff_sub->kind == ND_CAST)
          diff_sub = diff_sub->m.lhs;
        Node *sz_node = node->m.rhs;
        if (sz_node && sz_node->kind == ND_CAST)
          sz_node = sz_node->m.lhs;
        if (diff_sub && diff_sub->kind == ND_SUB && diff_sub->tok == node->tok &&
            sz_node && sz_node->kind == ND_NUM && sz_node->num.val > 1) {
          uint64_t elem_sz = (uint64_t)sz_node->num.val;
          uint32_t bits = (uint32_t)node->ty->size * 8u;
          if ((elem_sz & (elem_sz - 1u)) == 0u) {
            uint32_t sh = 0u;
            while ((elem_sz >> sh) > 1u) sh++;
            if (sh > 0u && sh < bits) {
              sb_printf(&fc->body_sb, "    %%t%d = sar.%s %%t%d, %u\n", r, pt, lv.id, sh);
              break;
            }
          }
        }
      }
      sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d [unsafe]\n",
                r, node->ty->is_unsigned ? "div_u" : "div_s", pt, lv.id, rv.id);
      break;
    }
    case ND_REM:
      sb_printf(&fc->body_sb, "    %%t%d = %s.%s %%t%d, %%t%d [unsafe]\n",
                r, node->ty->is_unsigned ? "rem_u" : "rem_s", pt, lv.id, rv.id);
      break;
    case ND_BITAND:
      sb_printf(&fc->body_sb, "    %%t%d = and.%s %%t%d, %%t%d\n", r, pt, lv.id, rv.id);
      break;
    case ND_BITOR:
      sb_printf(&fc->body_sb, "    %%t%d = or.%s %%t%d, %%t%d\n", r, pt, lv.id, rv.id);
      break;
    case ND_BITXOR:
      sb_printf(&fc->body_sb, "    %%t%d = xor.%s %%t%d, %%t%d\n", r, pt, lv.id, rv.id);
      break;
    case ND_SHL:
      sb_printf(&fc->body_sb, "    %%t%d = shl.%s %%t%d, %%t%d\n", r, pt, lv.id, rv.id);
      break;
    case ND_SHR:
      sb_printf(&fc->body_sb, "    %%t%d = shr.%s %%t%d, %%t%d\n", r, pt, lv.id, rv.id);
      break;
    case ND_SAR:
      sb_printf(&fc->body_sb, "    %%t%d = sar.%s %%t%d, %%t%d\n", r, pt, lv.id, rv.id);
      break;
    default:
      internal_error();
    }
    PirVal v = {r, pt};
    return emit_bitint_norm(v, node->ty);
  }

  default:
    error_tok(node->tok, "unsupported expression kind %d in PIR backend", (int)node->kind);
  }
}

/* =========================================================================
 * 11. Statement & Defer Generation
 * ========================================================================= */

static void gen_defr(Node *node) {
  DeferStmt *defr = node->dfr_from;
  DeferStmt *end = node->dfr_dest;
  while (defr != end) {
    if (defr->kind == DF_VLA_DEALLOC) {
      while (defr->next != end && defr->next->kind == DF_VLA_DEALLOC)
        defr = defr->next;
      if (fc->fn->dealloc_vla && !fc->terminated) {
        int sp = new_tid();
        int save_slot = fc->vla_sp_slot;
        int psz = pir_ptr_size();
        int pal = pir_ptr_align();
        if (defr->vla) {
          LocalInfo *li = register_local(defr->vla, false);
          if (li->vla_save_slot < 0)
            li->vla_save_slot = emit_entry_scalar_alloca("ptr", psz, pal);
          save_slot = li->vla_save_slot;
        }
        sb_printf(&fc->body_sb, "    %%t%d = load.ptr %%loc_%d, align %d\n", sp, save_slot, pal);
        sb_printf(&fc->body_sb, "    stackrestore %%t%d\n", sp);
      }
      defr = defr->next;
      continue;
    }
    if (defr->kind == DF_VM_BARRIER) {
      defr = defr->next;
      continue;
    }
    if (defr->kind == DF_CLEANUP_FN) {
      gen_expr(defr->cleanup_fn);
      defr = defr->next;
      continue;
    }
    if (defr->kind == DF_DEFER_STMT) {
      gen_stmt(defr->stmt);
      defr = defr->next;
      continue;
    }
    internal_error();
  }
}

static int64_t get_lbl_id(Node *lbl) {
  if (!lbl->lbl.id)
    lbl->lbl.id = ++fc->next_blk;
  return lbl->lbl.id;
}

static void name_labels(Node *lbl) {
  for (; lbl; lbl = lbl->lbl.next)
    lbl->lbl.id = ++fc->next_blk;
}

static int8_t expr_expect_hint(Node *n) {
  int8_t flip = 1;
  while (n) {
    if (n->expect_hint != 0)
      return (int8_t)(n->expect_hint * flip);
    if (n->kind == ND_CAST && n->m.lhs) {
      n = n->m.lhs;
      continue;
    }
    if (n->kind == ND_NOT && n->m.lhs) {
      flip = (int8_t)-flip;
      n = n->m.lhs;
      continue;
    }
    if ((n->kind == ND_NE || n->kind == ND_EQ) && n->m.lhs && n->m.rhs &&
        n->m.rhs->kind == ND_NUM && n->m.rhs->num.val == 0) {
      if (n->kind == ND_EQ)
        flip = (int8_t)-flip;
      n = n->m.lhs;
      continue;
    }
    break;
  }
  return 0;
}

static void gen_stmt(Node *node) {
  if (!node)
    return;
  emit_loc_if_needed(node->tok);

  switch (node->kind) {
  case ND_NULL_STMT:
    return;

  case ND_EXPR_STMT:
    gen_expr(node->m.lhs);
    return;

  case ND_BLOCK:
    name_labels(node->blk.local_labels);
    for (Node *n = node->blk.body; n; n = n->next)
      gen_stmt(n);
    gen_defr(node);
    return;

  case ND_IF: {
    int c = new_bid();
    int8_t hint = expr_expect_hint(node->ctrl.cond);
    PirVal cv = gen_expr(node->ctrl.cond);
    PirVal cb = emit_to_bool_i8_al(cv, node->ctrl.cond->ty, effective_lval_align(node->ctrl.cond));
    if (node->ctrl.els) {
      sb_printf(&fc->body_sb, "    br %%t%d, if_t_%d, if_e_%d\n", cb.id, c, c);
      fc->terminated = true;
      if (hint < 0) {
        sb_printf(&fc->body_sb, "\nif_e_%d:\n", c);
        fc->terminated = false;
        gen_stmt(node->ctrl.els);
        emit_jmp_id("if_end", c);
        sb_printf(&fc->body_sb, "\nif_t_%d:\n", c);
        fc->terminated = false;
        gen_stmt(node->ctrl.then);
        emit_label_id("if_end", c);
      } else {
        sb_printf(&fc->body_sb, "\nif_t_%d:\n", c);
        fc->terminated = false;
        gen_stmt(node->ctrl.then);
        emit_jmp_id("if_end", c);
        sb_printf(&fc->body_sb, "\nif_e_%d:\n", c);
        fc->terminated = false;
        gen_stmt(node->ctrl.els);
        emit_label_id("if_end", c);
      }
    } else if (hint < 0 && !fc->in_cold) {
      sb_printf(&fc->body_sb, "    br %%t%d, if_t_%d, if_end_%d\n", cb.id, c, c);
      fc->terminated = true;
      SBuf saved_body = fc->body_sb;
      fc->body_sb = fc->cold_sb;
      fc->in_cold = true;
      fc->last_file_no = -1;
      sb_printf(&fc->body_sb, "\nif_t_%d:\n", c);
      fc->terminated = false;
      gen_stmt(node->ctrl.then);
      emit_jmp_id("if_end", c);
      fc->cold_sb = fc->body_sb;
      fc->body_sb = saved_body;
      fc->in_cold = false;
      fc->last_file_no = -1;
      fc->terminated = true;
      emit_label_id("if_end", c);
    } else {
      sb_printf(&fc->body_sb, "    br %%t%d, if_t_%d, if_end_%d\n", cb.id, c, c);
      fc->terminated = true;
      sb_printf(&fc->body_sb, "\nif_t_%d:\n", c);
      fc->terminated = false;
      gen_stmt(node->ctrl.then);
      emit_label_id("if_end", c);
    }
    return;
  }

  case ND_FOR: {
    int c = new_bid();
    node->ctrl.id = c;
    if (node->ctrl.for_init)
      gen_stmt(node->ctrl.for_init);
    emit_label_id("for_cond", c);
    if (node->ctrl.cond) {
      PirVal cv = gen_expr(node->ctrl.cond);
      PirVal cb = emit_to_bool_i8_al(cv, node->ctrl.cond->ty, effective_lval_align(node->ctrl.cond));
      /* Branch to brk when condition is false so for_body is the fallthrough block! */
      int done = new_tid();
      sb_printf(&fc->body_sb, "    %%t%d = cmp_eq.i8 %%t%d, 0\n", done, cb.id);
      sb_printf(&fc->body_sb, "    br %%t%d, brk_%d, for_body_%d\n", done, c, c);
      fc->terminated = true;
      sb_printf(&fc->body_sb, "\nfor_body_%d:\n", c);
      fc->terminated = false;
    }
    gen_stmt(node->ctrl.then);
    emit_label_id("cont", c);
    if (node->ctrl.for_inc)
      gen_expr(node->ctrl.for_inc);
    gen_defr(node);
    emit_jmp_id("for_cond", c);
    emit_label_id("brk", c);
    return;
  }

  case ND_DO: {
    int c = new_bid();
    node->ctrl.id = c;
    emit_label_id("do_body", c);
    gen_stmt(node->ctrl.then);
    emit_label_id("cont", c);
    PirVal cv = gen_expr(node->ctrl.cond);
    PirVal cb = emit_to_bool_i8_al(cv, node->ctrl.cond->ty, effective_lval_align(node->ctrl.cond));
    sb_printf(&fc->body_sb, "    br %%t%d, do_body_%d, brk_%d\n", cb.id, c, c);
    fc->terminated = true;
    emit_label_id("brk", c);
    return;
  }

  case ND_SWITCH: {
    int c = new_bid();
    node->ctrl.id = c;
    PirVal val = gen_expr(node->ctrl.cond);
    ensure_open_block();

    /* Assign case IDs and emit native PIR v1.0.0 switch with .case / .range_s / .range_u. */
    bool is_u = node->ctrl.cond->ty->is_unsigned;
    int sw_bits = pir_ty_bits(val.ty);
    uint64_t u_mask = (sw_bits < 64) ? ((UINT64_C(1) << sw_bits) - 1) : ~UINT64_C(0);
    int case_cnt = 0;
    for (CaseRange *cr = node->ctrl.sw_cases; cr; cr = cr->next) {
      if (cr->label->kind != ND_DEFAULT && !cr->label->cases.id)
        cr->label->cases.id = ++case_cnt;
    }

    char def_lbl[64];
    if (node->ctrl.sw_default)
      snprintf(def_lbl, sizeof(def_lbl), "sw_def_%d", c);
    else
      snprintf(def_lbl, sizeof(def_lbl), "brk_%d", c);

    sb_printf(&fc->body_sb, "    switch.%s %%t%d, %s\n", val.ty, val.id, def_lbl);
    for (CaseRange *cr = node->ctrl.sw_cases; cr; cr = cr->next) {
      char tgt_lbl[64];
      if (cr->label->kind == ND_DEFAULT)
        snprintf(tgt_lbl, sizeof(tgt_lbl), "sw_def_%d", c);
      else
        snprintf(tgt_lbl, sizeof(tgt_lbl), "sw_c_%d_%" PRIi64, c, cr->label->cases.id);
      if (is_u) {
        uint64_t ulo = (uint64_t)cr->lo & u_mask;
        uint64_t uhi = (uint64_t)cr->hi & u_mask;
        if (ulo == uhi)
          sb_printf(&fc->body_sb, "        .case %" PRIu64 ", %s\n", ulo, tgt_lbl);
        else if (ulo < uhi)
          sb_printf(&fc->body_sb, "        .range_u %" PRIu64 ", %" PRIu64 ", %s\n", ulo, uhi, tgt_lbl);
      } else {
        int64_t slo = cr->lo;
        int64_t shi = cr->hi;
        if (sw_bits < 64) {
          int sh = 64 - sw_bits;
          slo = (int64_t)((uint64_t)slo << sh) >> sh;
          shi = (int64_t)((uint64_t)shi << sh) >> sh;
        }
        if (slo == shi)
          sb_printf(&fc->body_sb, "        .case %" PRIi64 ", %s\n", slo, tgt_lbl);
        else if (slo < shi)
          sb_printf(&fc->body_sb, "        .range_s %" PRIi64 ", %" PRIi64 ", %s\n", slo, shi, tgt_lbl);
      }
    }
    sb_printf(&fc->body_sb, "    .endswitch\n");
    fc->terminated = true;

    gen_stmt(node->ctrl.then);
    emit_label_id("brk", c);
    return;
  }

  case ND_CASE: {
    char buf[64];
    snprintf(buf, sizeof(buf), "sw_c_%" PRIi64 "_%" PRIi64,
             node->cases.parent_sw->ctrl.id, node->cases.id);
    emit_label(buf);
    return;
  }

  case ND_DEFAULT:
    emit_label_id("sw_def", node->cases.parent_sw->ctrl.id);
    return;

  case ND_LABEL:
    emit_label_id("lbl", get_lbl_id(node));
    return;

  case ND_BREAK:
    gen_defr(node);
    emit_jmp_id("brk", node->jmp.parent_loop->ctrl.id);
    return;

  case ND_CONT:
    gen_defr(node);
    emit_jmp_id("cont", node->jmp.parent_loop->ctrl.id);
    return;

  case ND_GOTO:
    gen_defr(node);
    emit_jmp_id("lbl", get_lbl_id(node->jmp.target));
    return;

  case ND_RETURN: {
    if (!node->m.lhs) {
      gen_defr(node);
      ensure_open_block();
      sb_printf(&fc->body_sb, "    ret\n");
      fc->terminated = true;
      return;
    }
    Type *rty = fc->fn->ty->return_ty;
    if (rty->kind == TY_VOID || (is_agg_ty(rty) && rty->size == 0)) {
      gen_expr(node->m.lhs);
      gen_defr(node);
      ensure_open_block();
      sb_printf(&fc->body_sb, "    ret\n");
      fc->terminated = true;
      return;
    }
    PirVal rv = gen_expr(node->m.lhs);
    if (fc->has_retbuf) {
      Type *urty = abi_ret_type(rty);
      int32_t dst_al = align_floor_pow2(abi_agg_align(urty));
      int32_t src_al = effective_lval_align(node->m.lhs);
      int32_t p2 = dst_al < src_al ? dst_al : src_al;
      int64_t rsz = is_agg_ty(urty) ? agg_copy_size(urty) : urty->size;
      int64_t ssz = is_agg_ty(node->m.lhs->ty) ? agg_copy_size(node->m.lhs->ty) : node->m.lhs->ty->size;
      ensure_open_block();
      if (ssz > 0 && ssz < rsz) {
        sb_printf(&fc->body_sb, "    memset %%__retbuf, 0, %" PRIi64 ", align %d\n", rsz, dst_al);
        sb_printf(&fc->body_sb, "    memcpy %%__retbuf, %%t%d, %" PRIi64 ", align %d\n",
                  rv.id, ssz, p2);
      } else {
        sb_printf(&fc->body_sb, "    memcpy %%__retbuf, %%t%d, %" PRIi64 ", align %d\n",
                  rv.id, rsz, p2);
      }
      gen_defr(node);
      ensure_open_block();
      sb_printf(&fc->body_sb, "    ret\n");
      fc->terminated = true;
      return;
    }
    if (is_darwin_a64_bitint_i32_abi(rty)) {
      const char *st = pir_scalar_ty_name(rty);
      if (strcmp(rv.ty, st) != 0)
        rv = emit_cast_val(rv, node->m.lhs->ty, rty);
      if (strcmp(rv.ty, "i32") != 0) {
        int ext = new_tid();
        sb_printf(&fc->body_sb, "    %%t%d = %s.i32 %%t%d\n", ext,
                  rty->is_unsigned ? "zext" : "sext", rv.id);
        rv.id = ext;
        rv.ty = "i32";
      }
    } else if (strcmp(rv.ty, fc->ret_pir_ty) != 0) {
      rv = emit_cast_val_al(rv, node->m.lhs->ty, rty, effective_lval_align(node->m.lhs));
    }
    gen_defr(node);
    ensure_open_block();
    sb_printf(&fc->body_sb, "    ret %%t%d\n", rv.id);
    fc->terminated = true;
    return;
  }

  default:
    error_tok(node->tok, "unsupported statement kind %d in PIR backend", (int)node->kind);
  }
}

/* =========================================================================
 * 11b. Structured PIR v1.0.0 Debug Info Emission (`-g`)
 * ========================================================================= */

static int dbg_register_display_file(int fno) {
  if (fno < 0 || fno >= display_files.len) {
    if (debug_files.len == 0) {
      if (display_files.len > 0) {
        ensure_debug_file_cap(0);
        debug_file_used[0] = true;
        debug_file_id[0] = 0;
        strarray_push(&debug_files, display_files.data[0]);
      } else {
        strarray_push(&debug_files, "<unknown>");
      }
    }
    return 0;
  }
  ensure_debug_file_cap(fno);
  if (!debug_file_used[fno]) {
    debug_file_used[fno] = true;
    debug_file_id[fno] = debug_files.len;
    strarray_push(&debug_files, display_files.data[fno]);
  }
  return debug_file_id[fno];
}

static int dbg_file_id_from_tok(Token *tok) {
  if (tok && tok->file && tok->display_file_no >= 0 && tok->display_file_no < display_files.len)
    return dbg_register_display_file(tok->display_file_no);
  return dbg_register_display_file(-1);
}

static int dbg_line_from_tok(Token *tok) {
  if (tok && tok->display_line_no > 0)
    return tok->display_line_no;
  return 1;
}

static const char *dbg_emit_base(const char *name, int bits, const char *enc) {
  char key[128];
  snprintf(key, sizeof(key), "base:%s:%d:%s", name, bits, enc);
  const char *ex = hashmap_get(&dbg_type_by_key, key);
  if (ex)
    return ex;
  char *id = arena_format(&cc1_arena, "!dt_%d", dbg_next_type_id++);
  char *kdup = arena_strdup(&cc1_arena, key);
  hashmap_put(&dbg_type_by_key, kdup, id);
  sb_printf(&dbg_types_sb, ".dbg_base %s, name=", id);
  sb_emit_escaped_str(&dbg_types_sb, name);
  sb_printf(&dbg_types_sb, ", bits=%d, enc=%s\n", bits, enc);
  return id;
}

static const char *dbg_emit_derived(const char *kind, const char *base_id, int bits) {
  char key[128];
  snprintf(key, sizeof(key), "der:%s:%s:%d", kind, base_id ? base_id : "void", bits);
  const char *ex = hashmap_get(&dbg_type_by_key, key);
  if (ex)
    return ex;
  char *id = arena_format(&cc1_arena, "!dt_%d", dbg_next_type_id++);
  char *kdup = arena_strdup(&cc1_arena, key);
  hashmap_put(&dbg_type_by_key, kdup, id);
  sb_printf(&dbg_types_sb, ".dbg_derived %s, kind=%s, base=%s",
            id, kind, base_id ? base_id : "void");
  if (bits > 0)
    sb_printf(&dbg_types_sb, ", bits=%d", bits);
  sb_printf(&dbg_types_sb, "\n");
  return id;
}

static const char *dbg_get_type_id(Type *ty);

static const char *dbg_emit_proc_type(Type *fnty) {
  const char *ret_id = NULL;
  if (fnty && fnty->return_ty && fnty->return_ty->kind != TY_VOID)
    ret_id = dbg_get_type_id(fnty->return_ty);

  SBuf plist;
  sb_init(&plist);
  bool first = true;
  if (fnty) {
    for (Obj *p = fnty->param_list; p; p = p->param_next) {
      if (!p->ty || p->ty->kind == TY_VOID)
        continue;
      const char *pid = dbg_get_type_id(p->ty);
      if (!pid)
        pid = dbg_emit_base("int", (int)(ty_int->size * 8), "signed");
      if (!first)
        sb_printf(&plist, ", ");
      first = false;
      sb_printf(&plist, "%s", pid);
    }
  }

  SBuf key_sb;
  sb_init(&key_sb);
  sb_printf(&key_sb, "fn:%s(%s)", ret_id ? ret_id : "void", plist.buf ? plist.buf : "");
  const char *ex = hashmap_get(&dbg_type_by_key, key_sb.buf);
  if (ex) {
    sb_free(&plist);
    sb_free(&key_sb);
    return ex;
  }

  char *id = arena_format(&cc1_arena, "!dt_%d", dbg_next_type_id++);
  char *kdup = arena_strdup(&cc1_arena, key_sb.buf);
  hashmap_put(&dbg_type_by_key, kdup, id);
  sb_printf(&dbg_types_sb, ".dbg_proc_type %s, ret=%s, params=(%s)\n",
            id, ret_id ? ret_id : "void", plist.buf ? plist.buf : "");
  sb_free(&plist);
  sb_free(&key_sb);
  return id;
}

static const char *dbg_get_type_id(Type *ty) {
  if (!ty || ty->kind == TY_VOID)
    return NULL;

  /* Peel CVR qualifiers one layer at a time (Q_ATOMIC is non-DWARF qualifier, ignored). */
  if (ty->qual & (Q_RESTRICT | Q_VOLATILE | Q_CONST)) {
    Type copy = *ty;
    if (!copy.origin)
      copy.origin = ty;
    if (ty->qual & Q_RESTRICT) {
      copy.qual &= ~Q_RESTRICT;
      const char *base_id = dbg_get_type_id(&copy);
      return dbg_emit_derived("restrict", base_id, 0);
    }
    if (ty->qual & Q_VOLATILE) {
      copy.qual &= ~Q_VOLATILE;
      const char *base_id = dbg_get_type_id(&copy);
      return dbg_emit_derived("volatile", base_id, 0);
    }
    copy.qual &= ~Q_CONST;
    const char *base_id = dbg_get_type_id(&copy);
    return dbg_emit_derived("const", base_id, 0);
  }

  /* Enums (both complete `is_enum` and incomplete `TY_ENUM_INCMP`). */
  if (ty->is_enum || ty->kind == TY_ENUM_INCMP) {
    Type *canon = ty->origin ? ty->origin : ty;
    char pkey[32];
    snprintf(pkey, sizeof(pkey), "E:%p", (void *)canon);
    const char *ex = hashmap_get(&dbg_record_by_ptr, pkey);
    if (ex)
      return ex;
    char *id = arena_format(&cc1_arena, "!dt_%d", dbg_next_type_id++);
    hashmap_put(&dbg_record_by_ptr, arena_strdup(&cc1_arena, pkey), id);

    const char *base_id;
    int64_t bytes;
    if (ty->kind == TY_ENUM_INCMP) {
      base_id = dbg_emit_base("int", (int)(ty_int->size * 8), "signed");
      bytes = ty_int->size;
    } else {
      Type under = *ty;
      under.is_enum = false;
      under.qual = Q_NONE;
      under.origin = NULL;
      base_id = dbg_get_type_id(&under);
      if (!base_id)
        base_id = dbg_emit_base("int", (int)(ty_int->size * 8), "signed");
      bytes = ty->size > 0 ? ty->size : ty_int->size;
    }
    Token *loc_tok = ty->tag ? ty->tag : (ty->enums ? ty->enums->name : NULL);
    int fid = dbg_file_id_from_tok(loc_tok);
    int line = dbg_line_from_tok(loc_tok);
    sb_printf(&dbg_types_sb, ".dbg_enum %s, name=", id);
    if (ty->tag)
      sb_emit_escaped_bytes(&dbg_types_sb, ty->tag->loc, (size_t)ty->tag->len, false);
    else
      sb_printf(&dbg_types_sb, "\"\"");
    sb_printf(&dbg_types_sb, ", base=%s, bytes=%" PRIi64 ", file=%d, line=%d\n",
              base_id, bytes, fid, line);
    for (EnumVal *ev = ty->enums; ev; ev = ev->next) {
      if (!ev->name)
        continue;
      sb_printf(&dbg_types_sb, "    .dbg_variant name=");
      sb_emit_escaped_bytes(&dbg_types_sb, ev->name->loc, (size_t)ev->name->len, false);
      sb_printf(&dbg_types_sb, ", value=%" PRIi64 "\n", ev->val);
    }
    sb_printf(&dbg_types_sb, ".enddbg\n");
    return id;
  }

  switch (ty->kind) {
  case TY_BOOL:
    return dbg_emit_base("_Bool", 8, "bool");
  case TY_PCHAR:
    return dbg_emit_base("char", 8, "char");
  case TY_CHAR:
    return dbg_emit_base(ty->is_unsigned ? "unsigned char" : "signed char",
                         8, ty->is_unsigned ? "unsigned" : "signed");
  case TY_SHORT:
    return dbg_emit_base(ty->is_unsigned ? "unsigned short" : "short",
                         (int)(ty->size * 8), ty->is_unsigned ? "unsigned" : "signed");
  case TY_INT:
    return dbg_emit_base(ty->is_unsigned ? "unsigned int" : "int",
                         (int)(ty->size * 8), ty->is_unsigned ? "unsigned" : "signed");
  case TY_LONG:
    return dbg_emit_base(ty->is_unsigned ? "unsigned long" : "long",
                         (int)(ty->size * 8), ty->is_unsigned ? "unsigned" : "signed");
  case TY_LONGLONG:
    return dbg_emit_base(ty->is_unsigned ? "unsigned long long" : "long long",
                         (int)(ty->size * 8), ty->is_unsigned ? "unsigned" : "signed");
  case TY_INT128:
    return dbg_emit_base(ty->is_unsigned ? "unsigned __int128" : "__int128",
                         128, ty->is_unsigned ? "unsigned" : "signed");
  case TY_FLOAT:
    return dbg_emit_base("float", 32, "float");
  case TY_DOUBLE:
    return dbg_emit_base("double", 64, "float");
  case TY_LDOUBLE:
    return dbg_emit_base("long double", 64, "float");
  case TY_BITINT: {
    char bname[64];
    snprintf(bname, sizeof(bname), "%s_BitInt(%" PRIi64 ")",
             ty->is_unsigned ? "unsigned " : "", ty->bit_cnt);
    return dbg_emit_base(bname, (int)ty->bit_cnt, ty->is_unsigned ? "unsigned" : "signed");
  }
  case TY_NULLPTR:
    return dbg_emit_base("nullptr_t", pir_ptr_size() * 8, "address");
  case TY_CFLOAT:
  case TY_CDOUBLE:
  case TY_CLDOUBLE: {
    bool is_f32 = (ty->kind == TY_CFLOAT);
    const char *cname = is_f32 ? "_Complex float" : "_Complex double";
    const char *ex = hashmap_get(&dbg_type_by_key, cname);
    if (ex)
      return ex;
    const char *et = dbg_emit_base(is_f32 ? "float" : "double", is_f32 ? 32 : 64, "float");
    char *id = arena_format(&cc1_arena, "!dt_%d", dbg_next_type_id++);
    hashmap_put(&dbg_type_by_key, arena_strdup(&cc1_arena, cname), id);
    int fid = dbg_register_display_file(-1);
    int64_t esz = is_f32 ? 4 : 8;
    sb_printf(&dbg_types_sb, ".dbg_composite %s, kind=struct, name=\"%s\", bytes=%" PRIi64
              ", align=%" PRIi64 ", file=%d, line=1\n", id, cname, esz * 2, esz, fid);
    sb_printf(&dbg_types_sb, "    .dbg_member name=\"__real\", type=%s, offset=0\n", et);
    sb_printf(&dbg_types_sb, "    .dbg_member name=\"__imag\", type=%s, offset=%" PRIi64 "\n", et, esz);
    sb_printf(&dbg_types_sb, ".enddbg\n");
    return id;
  }
  case TY_PTR: {
    const char *base_id = (ty->base && ty->base->kind != TY_VOID) ? dbg_get_type_id(ty->base) : NULL;
    return dbg_emit_derived("ptr", base_id, pir_ptr_size() * 8);
  }
  case TY_ARRAY:
  case TY_ARRAY_INCMP:
  case TY_VLA: {
    const char *elem_id = dbg_get_type_id(ty->base);
    if (!elem_id)
      elem_id = dbg_emit_base("char", 8, "char");
    char key[128];
    if (ty->kind == TY_ARRAY && ty->array_len >= 0)
      snprintf(key, sizeof(key), "arr:%s:%" PRIi64, elem_id, ty->array_len);
    else
      snprintf(key, sizeof(key), "arr:%s:?", elem_id);
    const char *ex = hashmap_get(&dbg_type_by_key, key);
    if (ex)
      return ex;
    char *id = arena_format(&cc1_arena, "!dt_%d", dbg_next_type_id++);
    hashmap_put(&dbg_type_by_key, arena_strdup(&cc1_arena, key), id);
    if (ty->kind == TY_ARRAY && ty->array_len >= 0)
      sb_printf(&dbg_types_sb, ".dbg_array %s, elem=%s, len=%" PRIi64 "\n", id, elem_id, ty->array_len);
    else
      sb_printf(&dbg_types_sb, ".dbg_array %s, elem=%s\n", id, elem_id);
    return id;
  }
  case TY_FUNC:
  case TY_FUNC_INCMP:
    return dbg_emit_proc_type(ty);
  case TY_STRUCT:
  case TY_UNION: {
    Type *canon = ty->origin ? ty->origin : ty;
    char pkey[32];
    snprintf(pkey, sizeof(pkey), "R:%p", (void *)canon);
    const char *ex = hashmap_get(&dbg_record_by_ptr, pkey);
    if (ex)
      return ex;
    /* Register ID BEFORE recursing on members to break self-referential pointer cycles! */
    char *id = arena_format(&cc1_arena, "!dt_%d", dbg_next_type_id++);
    hashmap_put(&dbg_record_by_ptr, arena_strdup(&cc1_arena, pkey), id);

    SBuf mem_sb;
    sb_init(&mem_sb);
    for (Member *m = ty->members; m; m = m->next) {
      if (m->is_bitfield && (!m->name || m->bit_width <= 0))
        continue;
      const char *mt = dbg_get_type_id(m->ty);
      if (!mt)
        mt = dbg_emit_base("char", 8, "char");
      sb_printf(&mem_sb, "    .dbg_member name=");
      if (m->name)
        sb_emit_escaped_bytes(&mem_sb, m->name->loc, (size_t)m->name->len, false);
      else
        sb_printf(&mem_sb, "\"\"");
      sb_printf(&mem_sb, ", type=%s, offset=%" PRIi64, mt, m->offset >= 0 ? m->offset : 0);
      if (m->is_bitfield)
        sb_printf(&mem_sb, ", bit_offset=%d, bit_size=%d",
                  m->bit_offset >= 0 ? m->bit_offset : 0, m->bit_width);
      sb_printf(&mem_sb, "\n");
    }

    Token *loc_tok = ty->tag ? ty->tag : (ty->members ? ty->members->name : NULL);
    int fid = dbg_file_id_from_tok(loc_tok);
    int line = dbg_line_from_tok(loc_tok);
    int64_t bytes = ty->size > 0 ? ty->size : 0;
    int32_t align = ty->align > 0 ? ty->align : 1;
    sb_printf(&dbg_types_sb, ".dbg_composite %s, kind=%s, name=",
              id, (ty->kind == TY_UNION) ? "union" : "struct");
    if (ty->tag)
      sb_emit_escaped_bytes(&dbg_types_sb, ty->tag->loc, (size_t)ty->tag->len, false);
    else
      sb_printf(&dbg_types_sb, "\"\"");
    sb_printf(&dbg_types_sb, ", bytes=%" PRIi64 ", align=%d, file=%d, line=%d\n",
              bytes, align, fid, line);
    if (mem_sb.len > 0)
      sb_append(&dbg_types_sb, mem_sb.buf, mem_sb.len);
    sb_printf(&dbg_types_sb, ".enddbg\n");
    sb_free(&mem_sb);
    return id;
  }
  default:
    return dbg_emit_base("int", (int)(ty_int->size * 8), "signed");
  }
}

static const char *dbg_emit_func_var(const char *name, Type *ty, int fid, int line,
                                     const char *scope_id, int arg_idx) {
  if (!name || !name[0] || !scope_id)
    return NULL;
  const char *tid = dbg_get_type_id(ty);
  if (!tid)
    tid = dbg_emit_base("int", (int)(ty_int->size * 8), "signed");
  char *vid = arena_format(&cc1_arena, "!v_%d", dbg_next_var_id++);
  sb_printf(&fc->dbg_fn_sb, ".dbg_var %s, name=", vid);
  sb_emit_escaped_str(&fc->dbg_fn_sb, name);
  sb_printf(&fc->dbg_fn_sb, ", type=%s, file=%d, line=%d, scope=%s", tid, fid, line, scope_id);
  if (arg_idx > 0)
    sb_printf(&fc->dbg_fn_sb, ", arg=%d", arg_idx);
  sb_printf(&fc->dbg_fn_sb, "\n");
  return vid;
}

static const char *dbg_emit_global_rec(Obj *var) {
  if (!opt_g || !var || !var->name || !var->name[0] || var->name[0] == '.' ||
      var->is_string_lit || var->is_compound_lit)
    return NULL;
  const char *tid = dbg_get_type_id(var->ty);
  if (!tid)
    return NULL;
  int fid = dbg_register_display_file(-1);
  char *gid = arena_format(&cc1_arena, "!gv_%d", dbg_next_gv_id++);
  sb_printf(&dbg_globals_sb, ".dbg_global %s, name=", gid);
  sb_emit_escaped_str(&dbg_globals_sb, var->name);
  sb_printf(&dbg_globals_sb, ", type=%s, file=%d, line=1, scope=!cu0\n", tid, fid);
  return gid;
}

/* =========================================================================
 * 12. Function Emission (`emit_text`)
 * ========================================================================= */

void emit_text(Obj *fn) {
  FnCtx ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.fn = fn;
  ctx.last_file_no = -1;
  ctx.last_line_no = -1;
  ctx.vla_sp_slot = -1;
  fc = &ctx;

  tbaa_prescan_func(fn);

  Type *rty = abi_ret_type(fn->ty->return_ty);
  ctx.has_retbuf = is_mem_val_ty(rty) && rty->size > 0;
  ctx.ret_pir_ty = ctx.has_retbuf ? "void" : pir_ret_ty_name(rty);

  if (opt_g) {
    Token *fn_tok = fn->body ? fn->body->tok : fn->ty->tag;
    ctx.dbg_fn_fid = dbg_file_id_from_tok(fn_tok);
    ctx.dbg_fn_line = dbg_line_from_tok(fn_tok);
    const char *fty_id = dbg_emit_proc_type(fn->ty);
    char *sp_id = arena_format(&cc1_arena, "!sp_%d", dbg_next_sp_id++);
    ctx.dbg_sp_id = sp_id;
    sb_printf(&ctx.dbg_fn_sb, ".dbg_proc %s, name=", sp_id);
    sb_emit_escaped_str(&ctx.dbg_fn_sb, fn->name ? fn->name : "");
    sb_printf(&ctx.dbg_fn_sb, ", link=");
    const char *dbg_link = pir_sym_name(fn);
    if (dbg_link && dbg_link[0] == '\x01')
      dbg_link++;
    sb_emit_escaped_str(&ctx.dbg_fn_sb, dbg_link);
    sb_printf(&ctx.dbg_fn_sb, ", file=%d, line=%d, type=%s, scope=!cu0\n",
              ctx.dbg_fn_fid, ctx.dbg_fn_line, fty_id);
  }

  /* Register parameters first so param order matches signature cleanly */
  bool build_internal_hdr = func_eligible_for_internal_cc(fn) &&
      (fn->is_static ||
       (!fn->export_fn && ((fn->is_always_inline && opt_fake_always_inline) || fn->is_gnu_inline)));

  SBuf hdr, ihdr;
  sb_init(&hdr);
  sb_init(&ihdr);

  sb_printf(&hdr, ".proc ");
  if (fn->is_weak)
    sb_printf(&hdr, "weak ");
  else if (!fn->is_static)
    sb_printf(&hdr, "export ");
  sb_emit_sym(&hdr, pir_sym_name(fn));
  sb_printf(&hdr, " (");

  if (build_internal_hdr) {
    sb_printf(&ihdr, ".proc ");
    sb_emit_sym(&ihdr, pir_sym_name(fn));
    sb_printf(&ihdr, " (");
  }

  bool first_p = true;
  if (ctx.has_retbuf) {
    sb_printf(&hdr, "%%__retbuf: retbuf(@%s) noalias", get_pir_agg_type_name(rty));
    first_p = false;
  }

  int arg_idx = 0;
  for (Obj *p = fn->ty->param_list; p; p = p->param_next) {
    arg_idx++;
    if (p->ty->size <= 0 && is_agg_ty(p->ty))
      continue;
    LocalInfo *li = register_local(p, true);
    if (!first_p) {
      sb_printf(&hdr, ", ");
      if (build_internal_hdr)
        sb_printf(&ihdr, ", ");
    }
    first_p = false;
    if (li->is_byval_param) {
      sb_printf(&hdr, "%%p_%d: byval(@%s) noalias", li->slot_id, get_pir_agg_type_name(p->ty));
    } else if (li->is_overaligned_byval) {
      sb_printf(&hdr, "%%p_%d: byval(@%s) noalias", li->slot_id, get_pir_agg_type_name(p->ty));
      int32_t src_al = align_floor_pow2(abi_agg_align(p->ty));
      sb_printf(&ctx.entry_sb, "    memcpy %%loc_%d, %%p_%d, %" PRId64 ", align %d\n",
                li->slot_id, li->slot_id, li->size, src_al);
    } else {
      const char *abi_ty = pir_abi_scalar_ty_name(p->ty);
      sb_printf(&hdr, "%%p_%d: %s%s", li->slot_id, abi_ty, pir_int_ext_attr(p->ty));
      if (p->ty->kind == TY_PTR && (p->ty->qual & Q_RESTRICT))
        sb_printf(&hdr, " noalias");
      if (build_internal_hdr) {
        sb_printf(&ihdr, "%%p_%d: %s", li->slot_id, abi_ty);
        if (p->ty->kind == TY_PTR && (p->ty->qual & Q_RESTRICT))
          sb_printf(&ihdr, " noalias");
      }
      int32_t p2 = align_floor_pow2(li->align);
      char pref[32];
      snprintf(pref, sizeof(pref), "%%p_%d", li->slot_id);
      if (strcmp(abi_ty, li->pir_ty) != 0) {
        int tr = new_tid();
        sb_printf(&ctx.entry_sb, "    %%t%d = trunc.%s %%p_%d\n", tr, li->pir_ty, li->slot_id);
        snprintf(pref, sizeof(pref), "%%t%d", tr);
      }
      PirVal pv = emit_bitint_norm_sb(&ctx.entry_sb, pref, li->pir_ty, p->ty, -1);
      if (pv.id >= 0)
        snprintf(pref, sizeof(pref), "%%t%d", pv.id);
      sb_printf(&ctx.entry_sb, "    store.%s %s, %%loc_%d, align %d\n",
                li->pir_ty, pref, li->slot_id, p2);
    }
    if (opt_g && ctx.dbg_sp_id && !li->dbg_emitted &&
        p->name && p->name[0] && p->name[0] != '.') {
      li->dbg_emitted = true;
      const char *vid = dbg_emit_func_var(p->name, p->ty, ctx.dbg_fn_fid, ctx.dbg_fn_line,
                                          ctx.dbg_sp_id, arg_idx);
      if (vid) {
        if (li->is_byval_param)
          sb_printf(&ctx.entry_sb, "    .dbg_declare %s, %%p_%d\n", vid, li->slot_id);
        else
          sb_printf(&ctx.entry_sb, "    .dbg_declare %s, %%loc_%d\n", vid, li->slot_id);
      }
    }
  }

  if (fn->ty->is_variadic) {
    if (!first_p)
      sb_printf(&hdr, ", ");
    sb_printf(&hdr, "...");
  }

  sb_printf(&hdr, ") : %s, cc \"c\"%s, nounwind", ctx.ret_pir_ty,
            ctx.has_retbuf ? "" : pir_ret_ext_attr(rty));
  if (fn->is_noreturn)
    sb_printf(&hdr, ", noreturn");
  if (fn->returns_twice)
    sb_printf(&hdr, ", returns_twice");
  if ((fn->is_pure || fn->is_const) && !ctx.has_retbuf && !fn->is_noreturn && !fn->returns_twice)
    sb_printf(&hdr, ", readonly");
  if (fn->is_noinline)
    sb_printf(&hdr, ", noinline");
  else if (fn->is_always_inline)
    sb_printf(&hdr, ", always_inline");
  else if (fn->is_inline)
    sb_printf(&hdr, ", inline");
  if (fn->section_name) {
    sb_printf(&hdr, ", section ");
    sb_emit_escaped_str(&hdr, fn->section_name);
  }
  if (opt_g && ctx.dbg_sp_id)
    sb_printf(&hdr, ", !dbg %s", ctx.dbg_sp_id);
  sb_printf(&hdr, "\nentry:\n");

  if (build_internal_hdr) {
    sb_printf(&ihdr, ") : %s, nounwind", ctx.ret_pir_ty);
    if (fn->is_noreturn)
      sb_printf(&ihdr, ", noreturn");
    if ((fn->is_pure || fn->is_const) && !ctx.has_retbuf && !fn->is_noreturn && !fn->returns_twice)
      sb_printf(&ihdr, ", readonly");
    if (fn->is_noinline)
      sb_printf(&ihdr, ", noinline");
    else if (fn->is_always_inline)
      sb_printf(&ihdr, ", always_inline");
    else if (fn->is_inline)
      sb_printf(&ihdr, ", inline");
    if (opt_g && ctx.dbg_sp_id)
      sb_printf(&ihdr, ", !dbg %s", ctx.dbg_sp_id);
    sb_printf(&ihdr, "\nentry:\n");
  }

  /* Collect all remaining local variables in scopes into entry allocas */
  collect_scope_locals(fn->ty->scopes);

  /* Save stack pointer in entry if function deallocates VLAs */
  if (fn->dealloc_vla) {
    int psz = pir_ptr_size();
    int pal = pir_ptr_align();
    ctx.vla_sp_slot = emit_entry_scalar_alloca("ptr", psz, pal);
    int sp = new_tid();
    sb_printf(&ctx.entry_sb, "    %%t%d = stacksave\n", sp);
    sb_printf(&ctx.entry_sb, "    store.ptr %%t%d, %%loc_%d, align %d\n", sp, ctx.vla_sp_slot, pal);
  }

  /* Emit function body */
  gen_stmt(fn->body);

  /* Close fallthrough block cleanly */
  if (!ctx.terminated) {
    if (fn->is_noreturn) {
      sb_printf(&ctx.body_sb, "    unreachable\n");
    } else if (!strcmp(ctx.ret_pir_ty, "void")) {
      sb_printf(&ctx.body_sb, "    ret\n");
    } else if (!strcmp(fn->name, "main") &&
               (!strcmp(ctx.ret_pir_ty, "i32") || !strcmp(ctx.ret_pir_ty, "i16"))) {
      sb_printf(&ctx.body_sb, "    ret 0\n");
    } else {
      int z = new_tid();
      if (!strcmp(ctx.ret_pir_ty, "f32") || !strcmp(ctx.ret_pir_ty, "f64"))
        sb_printf(&ctx.body_sb, "    %%t%d = const.%s 0.0\n", z, ctx.ret_pir_ty);
      else
        sb_printf(&ctx.body_sb, "    %%t%d = const.%s 0\n", z, ctx.ret_pir_ty);
      sb_printf(&ctx.body_sb, "    ret %%t%d\n", z);
    }
    ctx.terminated = true;
  }

  /* Assemble final function text */
  SBuf full;
  sb_init(&full);
  if (hdr.len)
    sb_append(&full, hdr.buf, hdr.len);
  if (ctx.entry_sb.len)
    sb_append(&full, ctx.entry_sb.buf, ctx.entry_sb.len);
  if (ctx.body_sb.len)
    sb_append(&full, ctx.body_sb.buf, ctx.body_sb.len);
  if (ctx.cold_sb.len)
    sb_append(&full, ctx.cold_sb.buf, ctx.cold_sb.len);
  sb_printf(&full, ".endproc\n\n");

  fn->output = calloc(1, sizeof(FuncObj));
  fn->output->buf = full.buf;
  fn->output->buflen = full.len;
  fn->output->c_hdr_len = hdr.len;
  if (build_internal_hdr) {
    fn->output->internal_hdr = ihdr.buf;
    fn->output->internal_hdr_len = ihdr.len;
  }
  fn->output->dbg_buf = ctx.dbg_fn_sb.buf;
  fn->output->dbg_len = ctx.dbg_fn_sb.len;
  /* Emit live static local variables NOW while ast_arena is still alive!
   * Store each entry with its PIR symbol name so codegen() deduplicates it
   * against top-level definitions and extern declarations. */
  StaticLvarOut *sl_list = NULL;
  int sl_cnt = 0, sl_cap = 0;
  {
    Obj head = {.next = fn->static_lvars};
    bool has_change;
    do {
      has_change = false;
      Obj *cur = &head;
      for (Obj *sv = head.next; sv; sv = sv->next) {
        if (sv->is_live || sv->is_used) {
          for (Relocation *rel = sv->rel; rel; rel = rel->next) {
            if (rel->var) {
              fc_add_ref(rel->var);
              if (rel->var->ty && rel->var->ty->kind == TY_FUNC)
                mark_func_requires_c_cc(rel->var);
            }
          }
          SBuf one_sb;
          sb_init(&one_sb);
          emit_global_def(&one_sb, sv);
          if (sl_cnt == sl_cap) {
            sl_cap = sl_cap ? sl_cap * 2 : 8;
            sl_list = pir_xrealloc(sl_list, (size_t)sl_cap * sizeof(StaticLvarOut));
          }
          sl_list[sl_cnt].sym_name = arena_strdup(&cc1_arena, pir_sym_name(sv));
          sl_list[sl_cnt].buf = one_sb.buf;
          sl_list[sl_cnt].len = one_sb.len;
          sl_cnt++;
          has_change = true;
          continue;
        }
        cur = cur->next = sv;
      }
      cur->next = NULL;
    } while (has_change);
  }

  fn->output->refs = ctx.refs;
  fn->output->ref_cnt = ctx.ref_cnt;
  fn->output->ref_cap = ctx.ref_cap;
  fn->output->static_lvars = sl_list;
  fn->output->static_lvar_cnt = sl_cnt;
  fn->output->tbaa_used_buckets = ctx.tbaa_used_buckets;
  tbaa_emitted_buckets |= ctx.tbaa_used_buckets;

  sb_free(&hdr);
  sb_free(&ctx.entry_sb);
  sb_free(&ctx.body_sb);
  sb_free(&ctx.cold_sb);
  free(ctx.locals);
  fc = NULL;
}

/* =========================================================================
 * 13. Global Data, Extern Declarations & Final Module Emission (`codegen`)
 * ========================================================================= */

static void mark_live(Obj *var) {
  if (!var || var->is_live)
    return;
  var->is_live = true;

  if (!var->is_definition) {
    if (var->alias_name) {
      Obj *alias = get_symbol_var(var->alias_name);
      if (alias && (alias->is_definition || alias->alias_name))
        mark_live(alias);
    }
    return;
  }

  if (var->ty->kind == TY_FUNC) {
    if (var->output) {
      for (int i = 0; i < var->output->ref_cnt; i++)
        mark_live(var->output->refs[i]);
    }
  } else {
    for (Relocation *rel = var->rel; rel; rel = rel->next) {
      if (rel->var)
        mark_live(rel->var);
    }
  }
}

static void emit_extern_decl(SBuf *sb, Obj *var) {
  const char *wpfx = var->is_weak ? "weak " : "";
  if (var->ty->kind == TY_FUNC) {
    sb_printf(sb, ".proc %sextern ", wpfx);
    sb_emit_sym(sb, pir_sym_name(var));
    sb_printf(sb, " ");
    format_pir_param_list(sb, var->ty, NULL, false);
    sb_printf(sb, ", nounwind");
    if (var->is_noreturn)
      sb_printf(sb, ", noreturn");
    if (var->returns_twice)
      sb_printf(sb, ", returns_twice");
    if ((var->is_pure || var->is_const) && !var->is_noreturn && !var->returns_twice) {
      Type *er = abi_ret_type(var->ty->return_ty);
      if (!(is_mem_val_ty(er) && er->size > 0))
        sb_printf(sb, ", readonly");
    }
    sb_printf(sb, "\n");
  } else {
    int32_t al = var->alt_align ? var->alt_align : (var->ty->align > 0 ? var->ty->align : 1);
    int32_t p2 = align_floor_pow2(al);
    int64_t sz = var->ty->size > 0 ? var->ty->size : 1;
    const char *seg = (var->kind == OBJ_TLS) ? ".tls" : ".data";
    sb_printf(sb, "%s %sextern ", seg, wpfx);
    sb_emit_sym(sb, pir_sym_name(var));
    sb_printf(sb, ", array(%" PRIi64 ", i8), align %d\n", sz, p2);
  }
}

static void emit_global_def(SBuf *sb, Obj *var) {
  int64_t sz = var->ty->size > 0 ? var->ty->size : 1;
  int32_t al = var->alt_align ? var->alt_align : (var->ty->align > 0 ? var->ty->align : 1);
  int32_t p2 = align_floor_pow2(al);

  const char *link = var->is_weak ? "weak " : (!var->is_static ? "export " : "");
  bool is_ro = (var->kind != OBJ_TLS) && (var->is_string_lit || is_const_var(var)) &&
               (var->init_data != NULL);
  const char *seg = (var->kind == OBJ_TLS) ? ".tls" : (is_ro ? ".rodata" : ".data");
  const char *gv_id = dbg_emit_global_rec(var);

  bool is_zero = (!var->init_data || var->ty->size <= 0);
  if (!is_zero && !var->rel) {
    bool all_zero = true;
    for (int64_t i = 0; i < sz; i++) {
      if (var->init_data[i] != 0) {
        all_zero = false;
        break;
      }
    }
    if (all_zero)
      is_zero = true;
  }

  sb_printf(sb, "%s %s", seg, link);
  sb_emit_sym(sb, pir_sym_name(var));
  if (is_zero)
    sb_printf(sb, ", array(%" PRIi64 ", i8)", sz);
  sb_printf(sb, ", align %d", p2);
  if (var->section_name) {
    sb_printf(sb, ", section ");
    sb_emit_escaped_str(sb, var->section_name);
  }
  if (gv_id)
    sb_printf(sb, ", !dbg %s", gv_id);
  sb_printf(sb, "\n");

  if (is_zero) {
    sb_printf(sb, "    .zero\n.enddata\n");
    return;
  }

  /* Emit flat item directives (.ptr, .zero, .bytes) */
  Relocation *rel = var->rel;
  int64_t pos = 0;

  while (pos < sz) {
    while (rel && rel->offset < pos)
      rel = rel->next;
    if (rel && rel->offset == pos) {
      sb_printf(sb, "    .ptr ");
      sb_emit_sym(sb, pir_sym_name(rel->var));
      if (rel->addend > 0)
        sb_printf(sb, " + %" PRIi64, rel->addend);
      else if (rel->addend < 0)
        sb_printf(sb, " - %" PRIu64, -(uint64_t)rel->addend);
      sb_printf(sb, "\n");
      rel = rel->next;
      pos += pir_ptr_size();
      continue;
    }

    int64_t limit = (rel && rel->offset > pos && rel->offset < sz) ? rel->offset : sz;
    if (var->init_data[pos] == 0) {
      int64_t zend = pos;
      while (zend < limit && var->init_data[zend] == 0)
        zend++;
      if (zend - pos >= 32) {
        sb_printf(sb, "    .zero %" PRIi64 "\n", zend - pos);
        pos = zend;
        continue;
      }
    }
    int64_t run = limit - pos;
    if (run > 64)
      run = 64;
    sb_printf(sb, "    .bytes ");
    sb_emit_escaped_bytes(sb, var->init_data + pos, (size_t)run, true);
    sb_printf(sb, "\n");
    pos += run;
  }
  sb_printf(sb, ".enddata\n");
}

int codegen(Obj *prog, FILE *out) {
  /* 1. Handle inline-only functions (same semantics as slimcc x64 codegen). */
  for (Obj *var = prog; var; var = var->next) {
    if (var->is_definition && var->ty->kind == TY_FUNC && !var->is_static && !var->export_fn) {
      if ((var->is_always_inline && opt_fake_always_inline) || var->is_gnu_inline) {
        var->is_static = true;
        continue;
      }
      var->is_definition = false;
      var->output = NULL;
      continue;
    }
  }

  /* 2. Mark all live globals, functions, aliases, and extern references. */
  for (Obj *var = prog; var; var = var->next) {
    if ((!var->is_static || var->is_used || var->is_constructor || var->is_destructor) &&
        (var->is_definition || var->alias_name))
      mark_live(var);
  }

  /* 2b. Disqualify any function whose address is taken in global initializers,
   *     aliased, or collides with a non-static/special symbol from cc "internal". */
  for (Obj *var = prog; var; var = var->next) {
    if (var->alias_name) {
      mark_func_requires_c_cc(var);
      Obj *target = get_symbol_var(var->alias_name);
      for (int hops = 0; target && !target->is_definition && target->alias_name && hops < 64; hops++)
        target = get_symbol_var(target->alias_name);
      if (target)
        mark_func_requires_c_cc(target);
    }
    if (var->ty && var->ty->kind == TY_FUNC) {
      if (!var->is_static || var->is_weak || var->asm_name || var->alias_name ||
          var->section_name || var->is_constructor || var->is_destructor ||
          var->is_used || var->returns_twice) {
        mark_func_requires_c_cc(var);
      }
    } else if (var->is_live && var->is_definition) {
      for (Relocation *rel = var->rel; rel; rel = rel->next) {
        if (rel->var && rel->var->ty && rel->var->ty->kind == TY_FUNC)
          mark_func_requires_c_cc(rel->var);
      }
    }
  }

  /* 2c. Final TU-wide TBAA safety scan across all file-scope tags and global objects
   *     so any late struct/union definitions or cross-struct global pointer relocations
   *     retroactively downgrade affected buckets in previously emitted functions. */
  if (opt_pir_opt_level >= 2) {
    if (tbaa_pending_unsafe_len > 0)
      tbaa_drain_pending_unsafe();
    if (tbaa_file_scope)
      tbaa_scan_scope_tags(tbaa_file_scope);
    for (Obj *var = prog; var; var = var->next) {
      tbaa_scan_type(var->ty, 0);
      if (var->compat_ty)
        tbaa_scan_type(var->compat_ty, 0);
      if (var->rel && var->ty) {
        Type *dst_rec = tbaa_unwrap_ptr_record(var->ty);
        if (dst_rec) {
          for (Relocation *rel = var->rel; rel; rel = rel->next) {
            if (!rel->var || !rel->var->ty)
              continue;
            Type *src_ty = tbaa_unwrap_array(rel->var->ty);
            if (src_ty && (src_ty->kind == TY_STRUCT || src_ty->kind == TY_UNION))
              tbaa_mark_distinct_records(dst_rec, src_ty);
          }
        }
      }
    }
    if (tbaa_pending_unsafe_len > 0)
      tbaa_drain_pending_unsafe();
  }

  /* 3. Build definitions FIRST (so an extern sharing an __asm__ name with a
   *    definition never suppresses the definition), then aliases, then extern declarations. */
  SBuf ext_sb, glob_sb;
  sb_init(&ext_sb);
  sb_init(&glob_sb);

  HashMap emitted_syms = {0};

  for (Obj *var = prog; var; var = var->next) {
    if (!var->is_live || !var->is_definition)
      continue;
    const char *sname = pir_sym_name(var);
    if (hashmap_get(&emitted_syms, sname))
      continue;
    hashmap_put(&emitted_syms, sname, (void *)1);
    if (var->ty->kind != TY_FUNC)
      emit_global_def(&glob_sb, var);
  }

  /* Emit symbol aliases (`.alias [linkage] @A, @B`) for live GNU alias attributes. */
  for (Obj *var = prog; var; var = var->next) {
    if (!var->is_live || !var->alias_name)
      continue;
    const char *sname = pir_sym_name(var);
    if (hashmap_get(&emitted_syms, sname))
      continue;
    Obj *target = get_symbol_var(var->alias_name);
    for (int hops = 0; target && !target->is_definition && target->alias_name && hops < 64; hops++)
      target = get_symbol_var(target->alias_name);
    if (!target || !target->is_definition)
      error("alias '%s' target '%s' is not defined in this translation unit",
            var->name ? var->name : sname, var->alias_name);
    hashmap_put(&emitted_syms, sname, (void *)1);
    const char *link = var->is_weak ? "weak " : (!var->is_static ? "export " : "");
    sb_printf(&glob_sb, ".alias %s", link);
    sb_emit_sym(&glob_sb, sname);
    sb_printf(&glob_sb, ", ");
    sb_emit_sym(&glob_sb, pir_sym_name(target));
    sb_printf(&glob_sb, "\n");
  }

  /* Emit .init_array / .fini_array entries for GNU constructor/destructor functions */
  int ctor_idx = 0, dtor_idx = 0;
  for (Obj *var = prog; var; var = var->next) {
    if (!var->is_live || !var->is_definition || var->ty->kind != TY_FUNC)
      continue;
    if (var->is_constructor) {
      sb_printf(&glob_sb, ".rodata @__pir_ctor_%d, align %d, section \".init_array\"\n    .ptr ",
                ctor_idx++, pir_ptr_align());
      sb_emit_sym(&glob_sb, pir_sym_name(var));
      sb_printf(&glob_sb, "\n.enddata\n");
    }
    if (var->is_destructor) {
      sb_printf(&glob_sb, ".rodata @__pir_dtor_%d, align %d, section \".fini_array\"\n    .ptr ",
                dtor_idx++, pir_ptr_align());
      sb_emit_sym(&glob_sb, pir_sym_name(var));
      sb_printf(&glob_sb, "\n.enddata\n");
    }
  }

  /* Emit live static local variables BEFORE extern declarations so a static
   * local definition sharing an __asm__ name wins over an extern declaration. */
  for (Obj *var = prog; var; var = var->next) {
    if (!var->is_live || !var->is_definition || var->ty->kind != TY_FUNC || !var->output)
      continue;
    for (int i = 0; i < var->output->static_lvar_cnt; i++) {
      StaticLvarOut *sl = &var->output->static_lvars[i];
      if (hashmap_get(&emitted_syms, sl->sym_name))
        continue;
      hashmap_put(&emitted_syms, sl->sym_name, (void *)1);
      if (sl->len > 0)
        sb_append(&glob_sb, sl->buf, sl->len);
    }
  }

  for (Obj *var = prog; var; var = var->next) {
    if (!var->is_live || var->is_definition)
      continue;
    const char *sname = pir_sym_name(var);
    if (hashmap_get(&emitted_syms, sname))
      continue;
    hashmap_put(&emitted_syms, sname, (void *)1);
    emit_extern_decl(&ext_sb, var);
  }

  /* Also emit any extern symbols referenced only via function refs/relocs (not in `prog` list) */
  for (Obj *var = prog; var; var = var->next) {
    if (!var->is_live || !var->is_definition || var->ty->kind != TY_FUNC || !var->output)
      continue;
    for (int i = 0; i < var->output->ref_cnt; i++) {
      Obj *r = var->output->refs[i];
      if (!r || r->is_definition)
        continue;
      const char *sname = pir_sym_name(r);
      if (hashmap_get(&emitted_syms, sname))
        continue;
      hashmap_put(&emitted_syms, sname, (void *)1);
      emit_extern_decl(&ext_sb, r);
    }
  }

  if (need_mulsc3 && !hashmap_get(&emitted_syms, "__mulsc3")) {
    const char *atn = get_pir_agg_type_name(ty_cfloat);
    sb_printf(&ext_sb, ".proc extern @__mulsc3 (retbuf(@%s) noalias, f32, f32, f32, f32) : void, cc \"c\", nounwind\n", atn);
  }
  if (need_divsc3 && !hashmap_get(&emitted_syms, "__divsc3")) {
    const char *atn = get_pir_agg_type_name(ty_cfloat);
    sb_printf(&ext_sb, ".proc extern @__divsc3 (retbuf(@%s) noalias, f32, f32, f32, f32) : void, cc \"c\", nounwind\n", atn);
  }
  if (need_muldc3 && !hashmap_get(&emitted_syms, "__muldc3")) {
    const char *atn = get_pir_agg_type_name(ty_cdouble);
    sb_printf(&ext_sb, ".proc extern @__muldc3 (retbuf(@%s) noalias, f64, f64, f64, f64) : void, cc \"c\", nounwind\n", atn);
  }
  if (need_divdc3 && !hashmap_get(&emitted_syms, "__divdc3")) {
    const char *atn = get_pir_agg_type_name(ty_cdouble);
    sb_printf(&ext_sb, ".proc extern @__divdc3 (retbuf(@%s) noalias, f64, f64, f64, f64) : void, cc \"c\", nounwind\n", atn);
  }

  if (need_atomic_lock_helpers) {
    sb_printf(&glob_sb, ".data weak @__pir_atomic_locks, array(256, i8), align 64\n    .zero\n.enddata\n");
  }

  /* 4. Emit final PIR v1.0.0 HIR module in canonical order! */
  const char *emit_target = (opt_pir_target && opt_pir_target[0])
                              ? opt_pir_target
                              : ((pir_tinfo.loaded && pir_tinfo.canon_triple[0])
                                   ? pir_tinfo.canon_triple
                                   : "generic");
  fprintf(out, ".target \"%s\"\n", emit_target);

  if (opt_g) {
    (void)dbg_register_display_file(-1);
    for (int i = 0; i < debug_files.len; i++) {
      SBuf fsb;
      sb_init(&fsb);
      sb_emit_escaped_str(&fsb, debug_files.data[i]);
      fprintf(out, ".file %d, %s\n", i, fsb.buf);
      sb_free(&fsb);
    }
#ifdef PATH_MAX
    char cwd_buf[PATH_MAX];
#else
    char cwd_buf[4096];
#endif
#ifdef _WIN32
    const char *cwd = _getcwd(cwd_buf, (int)sizeof(cwd_buf)) ? cwd_buf : ".";
#else
    const char *cwd = getcwd(cwd_buf, sizeof(cwd_buf)) ? cwd_buf : ".";
#endif
    SBuf dsb;
    sb_init(&dsb);
    sb_emit_escaped_str(&dsb, cwd);
    fprintf(out, "\n.dbg_cu !cu0, producer=\"cc-pir\", lang=\"c\", dir=%s, opt=%d\n",
            dsb.buf, opt_pir_opt_level >= 0 ? opt_pir_opt_level : 0);
    sb_free(&dsb);
    if (dbg_types_sb.len > 0)
      fwrite(dbg_types_sb.buf, 1, dbg_types_sb.len, out);
    if (dbg_globals_sb.len > 0)
      fwrite(dbg_globals_sb.buf, 1, dbg_globals_sb.len, out);
    for (Obj *var = prog; var; var = var->next) {
      if (!var->is_live || !var->is_definition || var->ty->kind != TY_FUNC || !var->output)
        continue;
      if (var->output->dbg_len > 0)
        fwrite(var->output->dbg_buf, 1, var->output->dbg_len, out);
    }
  }
  fprintf(out, "\n");

  for (int i = 0; i < pir_type_cnt; i++) {
    fprintf(out, ".type @%s, %s\n", pir_types[i].name, pir_types[i].def_str);
  }
  if (pir_type_cnt > 0)
    fprintf(out, "\n");

  for (int i = 0; i < pir_sig_cnt; i++) {
    fprintf(out, ".sig @%s %s\n", pir_sigs[i].name, pir_sigs[i].def_str);
  }
  if (pir_sig_cnt > 0)
    fprintf(out, "\n");

  if (ext_sb.len > 0) {
    fwrite(ext_sb.buf, 1, ext_sb.len, out);
    fprintf(out, "\n");
  }

  if (glob_sb.len > 0) {
    fwrite(glob_sb.buf, 1, glob_sb.len, out);
    fprintf(out, "\n");
  }

  for (Obj *var = prog; var; var = var->next) {
    if (!var->is_live || !var->is_definition || var->ty->kind != TY_FUNC || !var->output)
      continue;
    const char *buf = var->output->buf;
    size_t len = var->output->buflen;
    uint32_t patch_mask = var->output->tbaa_used_buckets & tbaa_retroactive_unsafe_buckets;
    const char *body_ptr = buf;
    size_t body_len = len;
    if (var->is_static && !var->is_weak && !var->asm_name && !var->alias_name &&
        !var->section_name && !var->is_constructor && !var->is_destructor &&
        !var->is_used && !var->returns_twice &&
        var->output->internal_hdr && !func_requires_c_cc(var)) {
      fwrite(var->output->internal_hdr, 1, var->output->internal_hdr_len, out);
      body_ptr = buf + var->output->c_hdr_len;
      body_len = len - var->output->c_hdr_len;
    } else if (var->is_static && len > 13 && strncmp(buf, ".proc export ", 13) == 0) {
      fwrite(".proc ", 1, 6, out);
      body_ptr = buf + 13;
      body_len = len - 13;
    }
    if (patch_mask != 0u)
      tbaa_fwrite_patched(out, body_ptr, body_len, patch_mask);
    else
      fwrite(body_ptr, 1, body_len, out);
  }

  if (need_atomic_lock_helpers) {
    const char *pit = pir_ptr_int_ty();
    fprintf(out,
      "\n"
      ".proc @__pir_atomic_lock (%%addr: ptr) : ptr, noinline, nounwind\n"
      "entry:\n"
      "    %%pi = ptrtoint.%s %%addr\n"
      "    %%sh = shr.%s %%pi, 4\n"
      "    %%idx = and.%s %%sh, 63\n"
      "    %%off = shl.%s %%idx, 2\n"
      "    %%tbl = addr @__pir_atomic_locks\n"
      "    %%lp = ptr_add.%s %%tbl, %%off\n"
      "    %%c1 = const.i32 1\n"
      "    jmp spin\n"
      "spin:\n"
      "    %%old = atomic_rmw.xchg.i32 %%lp, %%c1 [acquire]\n"
      "    %%busy = cmp_ne.i32 %%old, 0\n"
      "    br %%busy, spin, done\n"
      "done:\n"
      "    ret %%lp\n"
      ".endproc\n\n"
      ".proc @__pir_atomic_copy_n (%%laddr: ptr, %%dst: ptr, %%src: ptr, %%sz: %s) : void, noinline, nounwind\n"
      "entry:\n"
      "    %%lp = call @__pir_atomic_lock(%%laddr)\n"
      "    %%z = const.%s 0\n"
      "    jmp loop(%%z)\n"
      "loop (%%i: %s):\n"
      "    %%done = cmp_ge_u.%s %%i, %%sz\n"
      "    br %%done, unlock, step\n"
      "step:\n"
      "    %%ps = ptr_add.%s %%src, %%i\n"
      "    %%pd = ptr_add.%s %%dst, %%i\n"
      "    %%b = load.i8 %%ps, align 1\n"
      "    store.i8 %%b, %%pd, align 1\n"
      "    %%ni = add.%s %%i, 1\n"
      "    jmp loop(%%ni)\n"
      "unlock:\n"
      "    %%c0 = const.i32 0\n"
      "    atomic_store.i32 %%c0, %%lp [release]\n"
      "    ret\n"
      ".endproc\n\n"
      ".proc @__pir_atomic_exch_n (%%addr: ptr, %%newp: ptr, %%oldp: ptr, %%sz: %s) : void, noinline, nounwind\n"
      "entry:\n"
      "    %%lp = call @__pir_atomic_lock(%%addr)\n"
      "    %%z = const.%s 0\n"
      "    jmp loop(%%z)\n"
      "loop (%%i: %s):\n"
      "    %%done = cmp_ge_u.%s %%i, %%sz\n"
      "    br %%done, unlock, step\n"
      "step:\n"
      "    %%pa = ptr_add.%s %%addr, %%i\n"
      "    %%pn = ptr_add.%s %%newp, %%i\n"
      "    %%po = ptr_add.%s %%oldp, %%i\n"
      "    %%bo = load.i8 %%pa, align 1\n"
      "    %%bn = load.i8 %%pn, align 1\n"
      "    store.i8 %%bo, %%po, align 1\n"
      "    store.i8 %%bn, %%pa, align 1\n"
      "    %%ni = add.%s %%i, 1\n"
      "    jmp loop(%%ni)\n"
      "unlock:\n"
      "    %%c0 = const.i32 0\n"
      "    atomic_store.i32 %%c0, %%lp [release]\n"
      "    ret\n"
      ".endproc\n\n"
      ".proc @__pir_atomic_cas_n (%%addr: ptr, %%exp: ptr, %%des: ptr, %%sz: %s) : i8, noinline, nounwind\n"
      "entry:\n"
      "    %%lp = call @__pir_atomic_lock(%%addr)\n"
      "    %%z = const.%s 0\n"
      "    jmp cmploop(%%z)\n"
      "cmploop (%%i: %s):\n"
      "    %%done = cmp_ge_u.%s %%i, %%sz\n"
      "    br %%done, eq, chk\n"
      "chk:\n"
      "    %%pa = ptr_add.%s %%addr, %%i\n"
      "    %%pe = ptr_add.%s %%exp, %%i\n"
      "    %%ba = load.i8 %%pa, align 1\n"
      "    %%be = load.i8 %%pe, align 1\n"
      "    %%same = cmp_eq.i8 %%ba, %%be\n"
      "    %%ni = add.%s %%i, 1\n"
      "    br %%same, cmploop(%%ni), ne\n"
      "eq:\n"
      "    %%r1 = const.i8 1\n"
      "    jmp copyloop(%%z, %%addr, %%des, %%r1)\n"
      "ne:\n"
      "    %%r0 = const.i8 0\n"
      "    jmp copyloop(%%z, %%exp, %%addr, %%r0)\n"
      "copyloop (%%j: %s, %%dst: ptr, %%src: ptr, %%rv: i8):\n"
      "    %%cdone = cmp_ge_u.%s %%j, %%sz\n"
      "    br %%cdone, unlock, cstep\n"
      "cstep:\n"
      "    %%ps = ptr_add.%s %%src, %%j\n"
      "    %%pd = ptr_add.%s %%dst, %%j\n"
      "    %%b = load.i8 %%ps, align 1\n"
      "    store.i8 %%b, %%pd, align 1\n"
      "    %%nj = add.%s %%j, 1\n"
      "    jmp copyloop(%%nj, %%dst, %%src, %%rv)\n"
      "unlock:\n"
      "    %%c0 = const.i32 0\n"
      "    atomic_store.i32 %%c0, %%lp [release]\n"
      "    ret %%rv\n"
      ".endproc\n",
      pit, pit, pit, pit, pit,
      pit, pit, pit, pit, pit, pit, pit,
      pit, pit, pit, pit, pit, pit, pit, pit,
      pit, pit, pit, pit, pit, pit, pit, pit, pit, pit, pit, pit);
  }

  sb_free(&ext_sb);
  sb_free(&glob_sb);
  free(emitted_syms.buckets);
  free(tbaa_unsafe_keys);
  tbaa_unsafe_keys = NULL;
  tbaa_unsafe_cap = 0;
  tbaa_unsafe_len = 0;
  free(tbaa_seen_types);
  tbaa_seen_types = NULL;
  tbaa_seen_cap = 0;
  tbaa_seen_len = 0;
  free(tbaa_deep_unsafe_types);
  tbaa_deep_unsafe_types = NULL;
  tbaa_deep_unsafe_cap = 0;
  tbaa_deep_unsafe_len = 0;
  free(tbaa_pending_unsafe_types);
  tbaa_pending_unsafe_types = NULL;
  tbaa_pending_unsafe_cap = 0;
  tbaa_pending_unsafe_len = 0;
  tbaa_emitted_buckets = 0;
  tbaa_retroactive_unsafe_buckets = 0;
  tbaa_file_scope = NULL;
  return 0;
}
