#include "slimcc.h"

Type *ty_void = &(Type){.kind = TY_VOID, .size = 1, .align = 1};
Type *ty_bool = &(Type){.kind = TY_BOOL, .size = 1, .align = 1, .is_unsigned = true};
Type *ty_nullptr = &(Type){.kind = TY_NULLPTR, .size = 8, .align = 8};

Type *ty_pchar = &(Type){.kind = TY_PCHAR, .size = 1, .align = 1};

Type *ty_char = &(Type){.kind = TY_CHAR, .size = 1, .align = 1};
Type *ty_short = &(Type){.kind = TY_SHORT, .size = 2, .align = 2};
Type *ty_int = &(Type){.kind = TY_INT, .size = 4, .align = 4};
Type *ty_long = &(Type){.kind = TY_LONG, .size = 8, .align = 8};
Type *ty_llong = &(Type){.kind = TY_LONGLONG, .size = 8, .align = 8};
Type *ty_int128 = &(Type){.kind = TY_INT128, .size = 16, .align = 16};

Type *ty_uchar = &(Type){.kind = TY_CHAR, .size = 1, .align = 1, .is_unsigned = true};
Type *ty_ushort = &(Type){.kind = TY_SHORT, .size = 2, .align = 2, .is_unsigned = true};
Type *ty_uint = &(Type){.kind = TY_INT, .size = 4, .align = 4, .is_unsigned = true};
Type *ty_ulong = &(Type){.kind = TY_LONG, .size = 8, .align = 8, .is_unsigned = true};
Type *ty_ullong = &(Type){.kind = TY_LONGLONG, .size = 8, .align = 8, .is_unsigned = true};
Type *ty_uint128 = &(Type){.kind = TY_INT128, .size = 16, .align = 16, .is_unsigned = true};

Type *ty_float = &(Type){.kind = TY_FLOAT, .size = 4, .align = 4};
Type *ty_double = &(Type){.kind = TY_DOUBLE, .size = 8, .align = 8};
#ifdef BOOTSTRAP_NO_LDOUBLE
Type *ty_ldouble = &(Type){.kind = TY_LDOUBLE, .size = 8, .align = 8};
#else
Type *ty_ldouble = &(Type){.kind = TY_LDOUBLE, .size = 16, .align = 16};
#endif

Type *ty_cfloat = &(Type){.kind = TY_CFLOAT, .size = 8, .align = 4};
Type *ty_cdouble = &(Type){.kind = TY_CDOUBLE, .size = 16, .align = 8};
#ifdef BOOTSTRAP_NO_LDOUBLE
Type *ty_cldouble = &(Type){.kind = TY_CLDOUBLE, .size = 16, .align = 8};
#else
Type *ty_cldouble = &(Type){.kind = TY_CLDOUBLE, .size = 32, .align = 16};
#endif

Type *ty_size_t;
Type *ty_ptrdiff_t;

Type *ty_intmax_t;
Type *ty_uintmax_t;
Type *ty_eval_int;

Type *ty_char16_t;
Type *ty_char32_t;
Type *ty_wchar_t;

Type *enum_ty[8];
EnumType ety_of_int;

typedef struct {
  const char *model_macro1;
  const char *model_macro2;
  int32_t ptr_sz;
  int32_t int_sz;
  int32_t long_sz;
  int32_t wchar_sz;
  int32_t max_align;
  bool wchar_unsigned;
  const char *size_t_str;
  const char *ptrdiff_t_str;
  const char *wchar_t_str;
  const char *int16_str;
  const char *uint16_str;
  const char *int32_str;
  const char *uint32_str;
  const char *int64_str;
  const char *uint64_str;
  const char *intptr_str;
  const char *uintptr_str;
  const char *intmax_str;
  const char *uintmax_str;
} DataModelSpec;

static void set_ty_layout(Type *ty, int64_t sz, int32_t max_al) {
  ty->size = sz;
  ty->align = (max_al > 0 && sz > max_al) ? max_al : (int32_t)sz;
}

static void init_data_model(const DataModelSpec *m) {
  int32_t ma = m->max_align;
  set_ty_layout(ty_short, 2, ma);
  set_ty_layout(ty_ushort, 2, ma);
  set_ty_layout(ty_int, m->int_sz, ma);
  set_ty_layout(ty_uint, m->int_sz, ma);
  set_ty_layout(ty_long, m->long_sz, ma);
  set_ty_layout(ty_ulong, m->long_sz, ma);
  set_ty_layout(ty_llong, 8, ma);
  set_ty_layout(ty_ullong, 8, ma);
  int32_t i128_al = pir_i128_align();
  ty_int128->size = 16;
  ty_int128->align = (ma > 0 && i128_al > ma) ? ma : i128_al;
  ty_uint128->size = 16;
  ty_uint128->align = ty_int128->align;
  set_ty_layout(ty_nullptr, m->ptr_sz, ma);
  set_ty_layout(ty_float, 4, ma);
  set_ty_layout(ty_double, 8, ma);
#ifdef BOOTSTRAP_NO_LDOUBLE
  set_ty_layout(ty_ldouble, 8, ma);
  ty_cldouble->size = 16;
  ty_cldouble->align = (ma > 0 && 8 > ma) ? ma : 8;
#else
  set_ty_layout(ty_ldouble, ma > 0 ? 8 : 16, ma);
  ty_cldouble->size = ma > 0 ? 16 : 32;
  ty_cldouble->align = (ma > 0) ? ma : 16;
#endif
  ty_cfloat->size = 8;
  ty_cfloat->align = (ma > 0 && 4 > ma) ? ma : 4;
  ty_cdouble->size = 16;
  ty_cdouble->align = (ma > 0 && 8 > ma) ? ma : 8;

  if (m->model_macro1)
    define_macro(m->model_macro1, "1");
  if (m->model_macro2)
    define_macro(m->model_macro2, "1");

  define_macro("__SIZEOF_POINTER__", m->ptr_sz == 2 ? "2" : m->ptr_sz == 4 ? "4" : "8");
  define_macro("__SIZEOF_LONG_DOUBLE__", ty_ldouble->size == 8 ? "8" : "16");
  define_macro("__SIZEOF_DOUBLE__", "8");
  define_macro("__SIZEOF_FLOAT__", "4");
  define_macro("__SIZEOF_LONG_LONG__", "8");
  define_macro("__SIZEOF_LONG__", m->long_sz == 4 ? "4" : "8");
  define_macro("__SIZEOF_INT__", m->int_sz == 2 ? "2" : "4");
  define_macro("__SIZEOF_SHORT__", "2");

  define_macro("__LONG_LONG_MAX__", "0x7fffffffffffffffLL");
  define_macro("__LONG_MAX__", m->long_sz == 4 ? "0x7fffffffL" : "0x7fffffffffffffffL");
  define_macro("__INT_MAX__", m->int_sz == 2 ? "0x7fff" : "0x7fffffff");
  define_macro("__SHRT_MAX__", "0x7fff");
  define_macro("__SCHAR_MAX__", "0x7f");

  define_macro("__SIZEOF_SIZE_T__", m->ptr_sz == 2 ? "2" : m->ptr_sz == 4 ? "4" : "8");
  define_macro("__SIZEOF_PTRDIFF_T__", m->ptr_sz == 2 ? "2" : m->ptr_sz == 4 ? "4" : "8");
  define_macro("__SIZEOF_WCHAR_T__", m->wchar_sz == 2 ? "2" : "4");

  define_macro("__SIZE_TYPE__", m->size_t_str);
  define_macro("__PTRDIFF_TYPE__", m->ptrdiff_t_str);
  define_macro("__WCHAR_TYPE__", m->wchar_t_str);
  define_macro("__INT16_TYPE__", m->int16_str);
  define_macro("__UINT16_TYPE__", m->uint16_str);
  define_macro("__INT32_TYPE__", m->int32_str);
  define_macro("__UINT32_TYPE__", m->uint32_str);
  define_macro("__INT64_TYPE__", m->int64_str);
  define_macro("__UINT64_TYPE__", m->uint64_str);
  define_macro("__INTPTR_TYPE__", m->intptr_str);
  define_macro("__UINTPTR_TYPE__", m->uintptr_str);
  define_macro("__INTMAX_TYPE__", m->intmax_str);
  define_macro("__UINTMAX_TYPE__", m->uintmax_str);

  ty_size_t = (m->ptr_sz == 2) ? ty_uint : (m->ptr_sz == m->long_sz) ? ty_ulong : ty_ullong;
  ty_ptrdiff_t = (m->ptr_sz == 2) ? ty_int : (m->ptr_sz == m->long_sz) ? ty_long : ty_llong;
  ty_wchar_t = (m->wchar_sz == 2) ? (m->wchar_unsigned ? ty_ushort : ty_int) : ty_int;

  ty_intmax_t = (m->long_sz == 8) ? ty_long : ty_llong;
  ty_uintmax_t = (m->long_sz == 8) ? ty_ulong : ty_ullong;

  ty_char16_t = (m->int_sz == 2) ? ty_uint : ty_ushort;
  ty_char32_t = (m->int_sz == 2) ? ty_ulong : ty_uint;

  enum_ty[ETY_I8] = ty_char;
  enum_ty[ETY_U8] = ty_uchar;
  enum_ty[ETY_I16] = (m->int_sz == 2) ? ty_int : ty_short;
  enum_ty[ETY_U16] = (m->int_sz == 2) ? ty_uint : ty_ushort;
  enum_ty[ETY_I32] = (m->int_sz == 2) ? ty_long : ty_int;
  enum_ty[ETY_U32] = (m->int_sz == 2) ? ty_ulong : ty_uint;
  enum_ty[ETY_I64] = (m->long_sz == 8) ? ty_long : ty_llong;
  enum_ty[ETY_U64] = (m->long_sz == 8) ? ty_ulong : ty_ullong;

  ety_of_int = (m->int_sz == 2) ? ETY_I16 : ETY_I32;
}

void init_ty_lp64(void) {
  static const DataModelSpec spec = {
    .model_macro1 = "_LP64", .model_macro2 = "__LP64__",
    .ptr_sz = 8, .int_sz = 4, .long_sz = 8, .wchar_sz = 4,
    .size_t_str = "long unsigned int", .ptrdiff_t_str = "long int", .wchar_t_str = "int",
    .int16_str = "short int", .uint16_str = "short unsigned int",
    .int32_str = "int", .uint32_str = "unsigned int",
    .int64_str = "long int", .uint64_str = "long unsigned int",
    .intptr_str = "long int", .uintptr_str = "long unsigned int",
    .intmax_str = "long int", .uintmax_str = "long unsigned int",
  };
  init_data_model(&spec);
}

void init_ty_llp64(void) {
  static const DataModelSpec spec = {
    .model_macro1 = "_LLP64", .model_macro2 = "__LLP64__",
    .ptr_sz = 8, .int_sz = 4, .long_sz = 4, .wchar_sz = 2, .wchar_unsigned = true,
    .size_t_str = "long long unsigned int", .ptrdiff_t_str = "long long int",
    .wchar_t_str = "short unsigned int",
    .int16_str = "short int", .uint16_str = "short unsigned int",
    .int32_str = "int", .uint32_str = "unsigned int",
    .int64_str = "long long int", .uint64_str = "long long unsigned int",
    .intptr_str = "long long int", .uintptr_str = "long long unsigned int",
    .intmax_str = "long long int", .uintmax_str = "long long unsigned int",
  };
  init_data_model(&spec);
}

void init_ty_ilp32(void) {
  static const DataModelSpec spec = {
    .model_macro1 = "_ILP32", .model_macro2 = "__ILP32__",
    .ptr_sz = 4, .int_sz = 4, .long_sz = 4, .wchar_sz = 4,
    .size_t_str = "long unsigned int", .ptrdiff_t_str = "long int", .wchar_t_str = "int",
    .int16_str = "short int", .uint16_str = "short unsigned int",
    .int32_str = "int", .uint32_str = "unsigned int",
    .int64_str = "long long int", .uint64_str = "long long unsigned int",
    .intptr_str = "long int", .uintptr_str = "long unsigned int",
    .intmax_str = "long long int", .uintmax_str = "long long unsigned int",
  };
  init_data_model(&spec);
}

void init_ty_ip16(void) {
  DataModelSpec spec = {
    .ptr_sz = 2, .int_sz = 2, .long_sz = 4, .wchar_sz = 2,
    .max_align = is_avr_pir_target() ? 1 : 2,
    .size_t_str = "unsigned int", .ptrdiff_t_str = "int", .wchar_t_str = "int",
    .int16_str = "int", .uint16_str = "unsigned int",
    .int32_str = "long int", .uint32_str = "long unsigned int",
    .int64_str = "long long int", .uint64_str = "long long unsigned int",
    .intptr_str = "int", .uintptr_str = "unsigned int",
    .intmax_str = "long long int", .uintmax_str = "long long unsigned int",
  };
  init_data_model(&spec);
}

void init_ty_for_target(void) {
  if (is_ip16_pir_target())
    init_ty_ip16();
  else if (is_ilp32_pir_target())
    init_ty_ilp32();
  else if (is_llp64_pir_target())
    init_ty_llp64();
  else
    init_ty_lp64();
}

Type *new_type(TypeKind kind, int64_t size, int32_t align) {
  Type *ty = arena_calloc(&cc1_arena, sizeof(Type));
  ty->kind = kind;
  ty->size = size;
  ty->align = align;
  return ty;
}

Type *new_bitint(int64_t width, Token *tok) {
  if (width < 1 || width > 65535)
    error_tok(tok, "unsupported _BitInt bit width");

  int sz, align;

  if (width <= 8)
    sz = align = 1;
  else if (width <= 16)
    sz = align = 2;
  else if (width <= 32)
    sz = align = 4;
  else if (width <= 64)
    sz = align = 8;
  else if (is_x64_pir_target() || ty_int128->align < 16)
    sz = align_to(width, 64) / 8, align = 8;
  else
    sz = align_to(width, 128) / 8, align = 16;

  if (align > ty_int128->align)
    align = ty_int128->align;

  Type *ty = new_type(TY_BITINT, sz, align);
  ty->bit_cnt = width;
  return ty;
}

Type *copy_type(Type *ty) {
  Type *ret = arena_malloc(&cc1_arena, sizeof(Type));
  *ret = *ty;
  return ret;
}

static Type *copy_array_ty(Type *elem_ty, Type *ty) {
  if (!is_array(ty))
    return elem_ty;

  Type *ret = copy_type(ty);
  ret->base = copy_array_ty(elem_ty, ty->base);
  return ret;
}

Type *get_elem(Type *ty) {
  while (is_array(ty))
    ty = ty->base;
  return ty;
}

bool is_const_var(Obj *var) {
  return eff_qual(var->ty) & Q_CONST;
}

Type *unqual(Type *ty) {
  return ty->origin ? ty->origin : ty;
}

Type *tyof_unqual(Type *ty) {
  if (!is_array(ty))
    return unqual(ty);

  Type *elem_ty = get_elem(ty);
  if ((elem_ty->qual | Q_ATOMIC) == Q_ATOMIC) {
    bool has_alt_align = false;
    for (Type *t = ty; is_array(t); t = t->base)
      if ((has_alt_align = t->align != elem_ty->align))
        break;
    if (!has_alt_align)
      return ty;
  }

  if (elem_ty->origin) {
    if (elem_ty->qual & Q_ATOMIC)
      elem_ty = add_qual(Q_ATOMIC, elem_ty->origin, NULL);
    else
      elem_ty = elem_ty->origin;
  }

  ty = copy_array_ty(elem_ty, ty);
  for (Type *t = ty; is_array(t); t = t->base)
    t->align = elem_ty->align;
  return ty;
}

static void apply_atomic_size_align(Type *ret) {
  if ((ret->qual & Q_ATOMIC) && ret->size > 0) {
    if (ret->size == 3)
      ret->size = 4;
    else if (ret->size >= 5 && ret->size <= 7)
      ret->size = 8;
    else if (ret->size >= 9 && ret->size <= 15)
      ret->size = 16;
    if ((ret->size == 2 || ret->size == 4 || ret->size == 8 || ret->size == 16) &&
        ret->align < ret->size)
      ret->align = (int32_t)ret->size;
  }
}

Type *new_derived_type(Type *newty, QualMask qual, Type *ty) {
  if (is_array(ty))
    return copy_array_ty(new_derived_type(NULL, qual, get_elem(ty)), ty);

  int align = ty->align;
  ty = unqual(ty);

  if (!newty)
    newty = arena_malloc(&cc1_arena, sizeof(Type));
  *newty = *ty;
  newty->origin = ty;
  newty->qual = qual;
  newty->align = align;
  apply_atomic_size_align(newty);
  return newty;
}

Type *aligned_type(int align, Type *ty) {
  if (is_array(ty)) {
    Type *ret = copy_type(ty);
    ret->align = align;
    return ret;
  }

  Type *ret = new_derived_type(NULL, ty->qual, ty);
  ret->align = align;

  if (ty->size < 0) {
    ret->decl_next = ty->decl_next;
    ty->decl_next = ret;
  }
  return ret;
}

static Type *add_qual2(QualMask msk, Type *ty, Token *tok) {
  if (msk == (msk & ty->qual))
    return ty;
  if (tok && chk_qual_type(msk, ty))
    error_tok(tok, "invalid qualifier for type");

  return new_derived_type(NULL, msk | ty->qual, ty);
}

Type *add_qual(QualMask msk, Type *ty, Token *tok) {
  if (!msk)
    return ty;

  if (is_array(ty)) {
    if (tok && (msk & Q_ATOMIC))
      error_tok(tok, "invalid qualifier for type");
    return copy_array_ty(add_qual2(msk, get_elem(ty), tok), ty);
  }

  Type *ret = add_qual2(msk, ty, tok);
  if (ret != ty && ty->size < 0) {
    ret->decl_next = ty->decl_next;
    ty->decl_next = ret;
  }
  return ret;
}

bool chk_qual_type(QualMask qual, Type *ty) {
  if (ty->kind == TY_AUTO)
    return false;
  if (((qual | ty->qual) & (Q_RESTRICT | Q_ATOMIC)) == (Q_RESTRICT | Q_ATOMIC))
    return true;
  if (qual & Q_RESTRICT)
    if (ty->kind != TY_PTR || ty->base->kind == TY_FUNC || ty->base->kind == TY_FUNC_INCMP)
      return true;
  if (qual & Q_ATOMIC)
    if (is_decay_ty(ty) || ty->kind == TY_VOID || ty->size < 0)
      return true;
  if (is_iso_std && (qual & (Q_CONST | Q_VOLATILE)) &&
      (ty->kind == TY_FUNC || ty->kind == TY_FUNC_INCMP))
    return true;
  return false;
}

bool mem_iter(Member **mem) {
  Member *m = *mem;
  while (m && m->is_bitfield && !m->name)
    m = m->next;
  *mem = m;
  return m;
}

bool vmty_iter(Type **ty) {
  Type *t = *ty;
  if (t->base)
    t = t->base;
  else if (t->kind == TY_FUNC)
    t = t->return_ty;
  else
    t = NULL;
  *ty = t;
  return t;
}

bool is_pow_of_two(uint64_t val) {
  return !(val & (val - 1));
}

int next_pow_of_two(int val) {
  if (val > 32)
    return 64;
  if (val > 16)
    return 32;
  if (val > 8)
    return 16;
  return 8;
}

int64_t bit_size(Type *ty) {
  switch (ty->kind) {
  case TY_BOOL:   return 1;
  case TY_BITINT: return ty->bit_cnt;
  }
  return ty->size * 8;
}

int64_t bitint_buffer_size(Type *ty) {
  return MAX(ty->size, 8);
}

int32_t bitfield_footprint(Member *mem) {
  return align_to(mem->bit_width + mem->bit_offset, 8) / 8;
}

bool is_integer(Type *ty) {
  TypeKind k = ty->kind;
  return k == TY_BOOL ||
         k == TY_PCHAR ||
         k == TY_CHAR ||
         k == TY_SHORT ||
         k == TY_INT ||
         k == TY_LONG ||
         k == TY_LONGLONG ||
         k == TY_INT128;
}

bool is_int_class(Type *ty) {
  return is_integer(ty) || ty->kind == TY_BITINT;
}

bool is_flonum(Type *ty) {
  return ty->kind == TY_FLOAT || ty->kind == TY_DOUBLE || ty->kind == TY_LDOUBLE;
}

bool is_complex(Type *ty) {
  return ty->kind == TY_CFLOAT || ty->kind == TY_CDOUBLE || ty->kind == TY_CLDOUBLE;
}

Type *complex_elem_ty(Type *ty) {
  switch (ty->kind) {
  case TY_CFLOAT:   return ty_float;
  case TY_CDOUBLE:  return ty_double;
  case TY_CLDOUBLE: return ty_ldouble;
  default:          return NULL;
  }
}

bool is_numeric(Type *ty) {
  return is_int_class(ty) || is_flonum(ty) || is_complex(ty);
}

bool is_array(Type *ty) {
  return ty->kind == TY_ARRAY || ty->kind == TY_VLA;
}

bool is_decay_ty(Type *ty) {
  return is_array(ty) || ty->kind == TY_FUNC;
}

bool is_bitfield(Node *node) {
  return node->kind == ND_MEMBER && node->m.member->is_bitfield;
}

bool is_ptr(Type *ty) {
  return ty->kind == TY_PTR || ty->kind == TY_NULLPTR;
}

static bool is_bitfield2(Node *node, int *width) {
  switch (node->kind) {
  case ND_ASSIGN:
  case ND_ARITH_ASSIGN:
  case ND_POST_INCDEC:  return is_bitfield2(node->m.lhs, width);
  case ND_CHAIN:
  case ND_COMMA:        return is_bitfield2(node->m.rhs, width);
  case ND_STMT_EXPR:    return is_bitfield2(node->blk.result->m.lhs, width);
  case ND_MEMBER:
    if (node->m.member->is_bitfield) {
      *width = node->m.member->bit_width;
      return true;
    }
  }
  return false;
}

bool is_redundant_cast(Node *expr, Type *ty) {
  if (expr->kind != ND_CAST)
    return false;

  Type *ty2 = expr->ty;
  Type *ty3 = expr->m.lhs->ty;
  int sz = ty->size;
  int sz2 = ty2->size;
  int sz3 = ty3->size;

  if (is_integer(ty) && is_integer(ty2) && is_integer(ty3)) {
    if (ty3->kind == TY_BOOL)
      return true;
    if (ty2->kind == TY_BOOL)
      return false;
    if (ty->kind == TY_BOOL)
      return sz2 >= sz3;

    if (sz <= sz3)
      return sz <= sz2;
    if (sz <= sz2)
      return true;
    if (sz2 == sz3)
      return ty3->is_unsigned == ty2->is_unsigned;
    if (sz2 > sz3)
      return ty3->is_unsigned || !ty2->is_unsigned;
  }
  return false;
}

static void cast_if_not(Type *ty, Node **node) {
  if ((*node)->ty != ty)
    *node = new_cast(*node, ty);
}

static bool int_to_ptr(Node **node) {
  if (is_int_class((*node)->ty)) {
    *node = new_cast(*node, pointer_to(ty_void));
    return true;
  }
  return false;
}

static bool match_enum_val(EnumVal **e, int64_t val, Token *name) {
  for (EnumVal *ev = *e; ev; ev = ev->next) {
    if ((ev->val == val) && equal_tok(ev->name, name)) {
      if (ev == *e)
        (*e) = (*e)->next;
      return true;
    }
  }
  return false;
}

static bool is_enum_compat(EnumVal *ev1, EnumVal *ev2) {
  int64_t cnt = 0;
  for (EnumVal *ev = ev2; ev; ev = ev->next)
    cnt++;

  for (; ev1; ev1 = ev1->next) {
    if (!match_enum_val(&ev2, ev1->val, ev1->name))
      return false;
    cnt--;
  }
  return !cnt;
}

static int64_t *get_arr_len(Type *ty) {
  if ((ty->kind == TY_ARRAY && ty->array_len >= 0) ||
      (ty->kind == TY_VLA && !ty->vla_len_expr && ty->array_len >= 0))
    return &ty->array_len;
  return NULL;
}

static bool is_tag_compat(Type *t1, Type *t2) {
  return opt_std >= STD_C23 && t1->tag && t2->tag && equal_tok(t1->tag, t2->tag);
}

static bool is_qual_compat(Type *t1, Type *t2) {
  return get_elem(t1)->qual == get_elem(t2)->qual;
}

typedef struct {
  Type *a;
  Type *b;
} CompatPair;

static CompatPair compat_vis[256];
static int compat_vis_cnt;

bool is_record_compat(Type *t1, Type *t2, bool is_redecl) {
  if (t1->origin)
    t1 = t1->origin;
  if (t2->origin)
    t2 = t2->origin;
  if (t1 == t2)
    return true;
  if (t1->size < 0 ||
      t2->size < 0 ||
      t1->align != t2->align ||
      t1->is_flexible != t2->is_flexible)
    return false;

  for (int i = 0; i < compat_vis_cnt; i++) {
    if ((compat_vis[i].a == t1 && compat_vis[i].b == t2) ||
        (compat_vis[i].a == t2 && compat_vis[i].b == t1))
      return true;
  }
  if (compat_vis_cnt >= 256)
    return false;
  int saved_cnt = compat_vis_cnt;
  compat_vis[compat_vis_cnt++] = (CompatPair){t1, t2};

  bool ok = true;
  Member *mem1 = t1->members;
  Member *mem2 = t2->members;
  while (mem1 && mem2) {
    if (mem1->offset != mem2->offset ||
        mem1->alt_align != mem2->alt_align ||
        mem1->is_bitfield != mem2->is_bitfield ||
        mem1->bit_offset != mem2->bit_offset ||
        mem1->bit_width != mem2->bit_width) {
      ok = false;
      break;
    }

    if (!mem1->name != !mem2->name) {
      ok = false;
      break;
    }
    if (mem1->name && !equal_tok(mem1->name, mem2->name)) {
      ok = false;
      break;
    }

    Type *m1 = mem1->ty;
    Type *m2 = mem2->ty;
    if (m1->kind != m2->kind) {
      ok = false;
      break;
    }

    if (m1->kind == TY_STRUCT || m1->kind == TY_UNION) {
      if (!mem1->name != !m1->tag ||
          !mem2->name != !m2->tag ||
          (m1->tag && !equal_tok(m1->tag, m2->tag))) {
        ok = false;
        break;
      }
      if (!is_qual_compat(m1, m2) || !is_record_compat(m1, m2, is_redecl)) {
        ok = false;
        break;
      }
    } else {
      if (is_redecl && m1->is_enum != m2->is_enum) {
        ok = false;
        break;
      }

      if (!is_compatible2(m1, m2)) {
        ok = false;
        break;
      }
    }
    mem1 = mem1->next;
    mem2 = mem2->next;
  }
  compat_vis_cnt = saved_cnt;
  return ok && (!mem1 == !mem2);
}

bool is_compatible2(Type *t1, Type *t2) {
  return is_qual_compat(t1, t2) && is_compatible(t1, t2);
}

bool is_compatible(Type *t1, Type *t2) {
  if (t1->origin)
    t1 = t1->origin;

  if (t2->origin)
    t2 = t2->origin;

  if (t1 == t2)
    return true;

  if (is_array(t1) && is_array(t2)) {
    int64_t *len1 = get_arr_len(t1);
    int64_t *len2 = get_arr_len(t2);

    if (!len1 || !len2 || *len1 == *len2)
      return is_compatible2(t1->base, t2->base);
    return false;
  }

  if (t1->kind != t2->kind)
    return false;

  switch (t1->kind) {
  case TY_BITINT:
    if (t1->bit_cnt != t2->bit_cnt)
      return false;
  case TY_PCHAR:
  case TY_CHAR:
  case TY_SHORT:
  case TY_INT:
  case TY_LONG:
  case TY_LONGLONG:
  case TY_INT128:
    if (t1->is_enum && t2->is_enum) {
      if (!(t1->is_fixed_enum == t2->is_fixed_enum &&
            is_tag_compat(t1, t2) &&
            is_enum_compat(t1->enums, t2->enums)))
        return false;
    }
    return t1->is_unsigned == t2->is_unsigned;
  case TY_PTR:  return is_compatible2(t1->base, t2->base);
  case TY_FUNC: {
    if (!is_compatible2(t1->return_ty, t2->return_ty))
      return false;
    if (t1->is_oldstyle || t2->is_oldstyle) {
      if (t1->is_oldstyle && t2->is_oldstyle)
        return true;
      Type *old = t1->is_oldstyle ? t1 : t2;
      Type *proto = t1->is_oldstyle ? t2 : t1;
      if (proto->is_variadic)
        return false;
      if (old->is_oldstyle_def) {
        Obj *po = old->param_list;
        Obj *pp = proto->param_list;
        for (; po && pp; po = po->param_next, pp = pp->param_next) {
          if (!!(po->ty->qual & Q_ATOMIC) != !!(pp->ty->qual & Q_ATOMIC))
            return false;
          Type *ot = unqual(po->ty);
          Type *pt = unqual(pp->ty);
          if ((is_integer(pt) && pt->size < ty_int->size) || pt->kind == TY_FLOAT)
            return false;
          if (is_integer(ot) && ot->size < ty_int->size)
            ot = ty_int;
          else if (ot->kind == TY_FLOAT)
            ot = ty_double;
          if (!is_compatible(ot, pt))
            return false;
        }
        return !po && !pp;
      }
      for (Obj *p = proto->param_list; p; p = p->param_next) {
        Type *pt = p->ty;
        if ((is_integer(pt) && pt->size < ty_int->size) || pt->kind == TY_FLOAT)
          return false;
      }
      return true;
    }
    if (t1->is_variadic != t2->is_variadic)
      return false;
    Obj *p1 = t1->param_list;
    Obj *p2 = t2->param_list;
    for (; p1 && p2; p1 = p1->param_next, p2 = p2->param_next) {
      if (!!(p1->ty->qual & Q_ATOMIC) != !!(p2->ty->qual & Q_ATOMIC))
        return false;
      if (!is_compatible(p1->ty, p2->ty))
        return false;
    }
    return p1 == NULL && p2 == NULL;
  }
  case TY_STRUCT:
  case TY_UNION:  return is_tag_compat(t1, t2) && is_record_compat(t1, t2, false);
  }
  return false;
}

Type *pointer_to(Type *base) {
  int psz = pir_ptr_size();
  int pal = pir_ptr_align();
  if (base == ty_void) {
    static Type *vp;
    if (!vp || vp->size != psz || vp->align != pal) {
      vp = new_type(TY_PTR, psz, pal);
      vp->base = base;
      vp->is_unsigned = true;
    }
    return vp;
  }
  Type *ty = new_type(TY_PTR, psz, pal);
  ty->base = base;
  ty->is_unsigned = true;
  return ty;
}

Type *ptr_decay(Type *ty) {
  if (is_array(ty))
    return pointer_to(ty->base);
  if (ty->kind == TY_FUNC)
    return pointer_to(ty);
  return ty;
}

void chk_not_register_array(Node *node) {
  if (!is_iso_std || !node || !node->ty || !is_array(node->ty))
    return;
  Node *base = node;
  while (base->kind == ND_MEMBER)
    base = base->m.lhs;
  if (base->kind == ND_VAR && base->m.var->is_register)
    error_tok(node->tok, "cannot compute address of register array");
}

void ptr_convert(Node **node) {
  add_type(*node);
  Type *orig = (*node)->ty;
  chk_not_register_array(*node);
  Type *ty = ptr_decay(orig);
  if (ty != orig)
    *node = new_cast(*node, ty);
}

static Type *rebind_ptr_base(Type *ptr_ty, Type *new_base) {
  Type *res = copy_type(ptr_ty);
  res->base = new_base;
  if (res->qual) {
    Type *u = copy_type(res);
    u->qual = 0;
    u->origin = NULL;
    res->origin = u;
  } else {
    res->origin = NULL;
  }
  return res;
}

static Obj *merge_composite_params(Obj *p1, Obj *p2, bool pick_second) {
  Obj head = {0};
  Obj *cur = &head;
  for (; p1 && p2; p1 = p1->param_next, p2 = p2->param_next) {
    Obj *np = arena_calloc(&cc1_arena, sizeof(Obj));
    *np = *(pick_second ? p2 : p1);
    np->ty = composite_type(p1->ty, p2->ty);
    np->param_next = NULL;
    cur = cur->param_next = np;
  }
  return head.param_next;
}

Type *composite_type(Type *t1, Type *t2) {
  if (!t1 || !t2 || t1 == t2)
    return t1 ? t1 : t2;
  if (is_array(t1) && is_array(t2)) {
    Type *base = composite_type(t1->base, t2->base);
    if (t1->kind == TY_ARRAY && t1->size >= 0)
      return base->kind == TY_VLA ? vla_of(base, NULL, t1->array_len) : array_of(base, t1->array_len);
    if (t2->kind == TY_ARRAY && t2->size >= 0)
      return base->kind == TY_VLA ? vla_of(base, NULL, t2->array_len) : array_of(base, t2->array_len);
    int64_t *l1 = get_arr_len(t1);
    int64_t *l2 = get_arr_len(t2);
    if (l1 || l2)
      return vla_of(base, NULL, l1 ? *l1 : *l2);
    if (t1->kind == TY_VLA || t2->kind == TY_VLA) {
      Type *src = (t2->kind == TY_VLA && (t2->vla_len_val || t2->vla_len_expr)) ? t2
                : (t1->kind == TY_VLA && (t1->vla_len_val || t1->vla_len_expr)) ? t1
                : (t1->kind == TY_VLA ? t1 : t2);
      Type *v = vla_of(base, src->vla_len_expr, src->array_len);
      v->vla_len_val = src->vla_len_val;
      return v;
    }
    return array_of(base, -1);
  }
  if (t1->kind == TY_PTR && t2->kind == TY_PTR)
    return rebind_ptr_base(t1, composite_type(t1->base, t2->base));
  if (t1->kind == TY_FUNC && t2->kind == TY_FUNC) {
    bool use_t2 = (t1->is_oldstyle && !t2->is_oldstyle) ||
                  (t1->is_oldstyle && t2->is_oldstyle && !t1->is_oldstyle_def && t2->is_oldstyle_def);
    Type *res = copy_type(use_t2 ? t2 : t1);
    res->return_ty = composite_type(t1->return_ty, t2->return_ty);
    if ((!t1->is_oldstyle && !t2->is_oldstyle) ||
        (t1->is_oldstyle && !t2->is_oldstyle && t1->is_oldstyle_def) ||
        (!t1->is_oldstyle && t2->is_oldstyle && t2->is_oldstyle_def))
      res->param_list = merge_composite_params(t1->param_list, t2->param_list, use_t2);
    return res;
  }
  return t1;
}

void unqual_rtn_ty(Type *ty, Token *tok) {
  Type *return_ty = ty->return_ty;

  if (is_decay_ty(return_ty))
    error_tok(tok, "invalid function return type");
}

Type *func_type(TypeKind kind, Type *return_ty) {
  Type *ty = new_type(kind, 1, 1);
  ty->return_ty = return_ty;
  return ty;
}

Type *get_func_ty(Node *node) {
  add_type(node);
  Type *ty = node->ty;
  if (ty->kind == TY_FUNC)
    return ty;
  if (ty->kind == TY_PTR && ty->base->kind == TY_FUNC)
    return ty->base;
  error_tok(node->tok, "not a function");
}

Type *array_type(Type *base) {
  Type *ty = arena_calloc(&cc1_arena, sizeof(Type));
  ty->base = base;
  return ty;
}

void array_setty(Type *ty, Type *base, int64_t len) {
  ty->kind = TY_ARRAY;
  if (base->size > 0 && len > INT64_MAX / base->size)
    error("array size is too large");
  ty->size = (len < 0) ? -1 : base->size * len;
  ty->align = base->align;
  ty->array_len = len;
}

Type *array_of(Type *base, int64_t len) {
  Type *ty = array_type(base);
  array_setty(ty, base, len);
  return ty;
}

void vla_setty(Type *ty, Node *len, int64_t arr_len) {
  ty->kind = TY_VLA;
  if (ty->base && ty->base->align > 0)
    ty->align = ty->base->align;
  if (len) {
    add_type(len);
    cast_if_not(ty_size_t, &len);
    ty->vla_len_expr = len;
  } else {
    ty->array_len = arr_len;
  }
}

static bool is_compatible_ptr_target(Type *t1, Type *t2, bool check_atomic) {
  if (is_array(t1) && is_array(t2)) {
    int64_t *len1 = get_arr_len(t1);
    int64_t *len2 = get_arr_len(t2);
    if (!len1 || !len2 || *len1 == *len2)
      return is_compatible_ptr_target(t1->base, t2->base, check_atomic);
    return false;
  }
  if (check_atomic && !!(t1->qual & Q_ATOMIC) != !!(t2->qual & Q_ATOMIC))
    return false;
  return is_compatible(t1, t2);
}

bool is_compatible_unqual_ptr_target(Type *t1, Type *t2) {
  return is_compatible_ptr_target(t1, t2, true);
}

Type *vla_of(Type *base, Node *len, int64_t arr_len) {
  Type *ty = array_type(base);
  vla_setty(ty, len, arr_len);
  return ty;
}

static bool is_compatible_assign_ptr_target(Type *t1, Type *t2) {
  return is_compatible_ptr_target(t1, t2, false);
}

Node *assign_cast(Type *to_ty, Node *expr) {
  add_type(expr);

  if (is_ptr(to_ty)) {
    ptr_convert(&expr);
    if (is_ptr(expr->ty)) {
      if (is_iso_std && to_ty->kind == TY_PTR && expr->ty->kind == TY_PTR &&
          !is_null_ptr_constant(expr)) {
        bool to_fn = (to_ty->base->kind == TY_FUNC || to_ty->base->kind == TY_FUNC_INCMP);
        bool ex_fn = (expr->ty->base->kind == TY_FUNC || expr->ty->base->kind == TY_FUNC_INCMP);
        if ((to_ty->base->kind == TY_VOID && ex_fn) ||
            (expr->ty->base->kind == TY_VOID && to_fn) ||
            (to_ty->base->kind != TY_VOID && expr->ty->base->kind != TY_VOID &&
             !is_compatible_assign_ptr_target(to_ty->base, expr->ty->base)))
          error_tok(expr->tok, "incompatible pointer types");
        if ((!expr->tok || !expr->tok->file || !expr->tok->file->is_syshdr)) {
          Type *tb = to_ty->base, *eb = expr->ty->base;
          QualMask tq = eff_qual(tb);
          QualMask eq = eff_qual(eb);
          bool either_void = (tb->kind == TY_VOID || eb->kind == TY_VOID);
          if (!either_void && (tq & Q_ATOMIC) != (eq & Q_ATOMIC))
            error_tok(expr->tok, "incompatible pointer types");
          if (eq & ~tq & (Q_CONST | Q_VOLATILE | Q_RESTRICT))
            error_tok(expr->tok, "assignment discards qualifiers from pointer target type");
          while (is_array(tb) && is_array(eb)) {
            tb = tb->base;
            eb = eb->base;
            if ((tb->qual & Q_ATOMIC) != (eb->qual & Q_ATOMIC))
              error_tok(expr->tok, "incompatible pointer types");
            if (eb->qual & ~tb->qual & (Q_CONST | Q_VOLATILE | Q_RESTRICT))
              error_tok(expr->tok, "assignment discards qualifiers from pointer target type");
          }
        }
      }
      return expr;
    }
    if (is_null_ptr_constant(expr))
      return new_cast(expr, to_ty);
  } else if (is_compatible(to_ty, expr->ty)) {
    if (to_ty->kind != TY_VOID && to_ty->size >= 0)
      return expr;
  } else if (is_numeric(to_ty)) {
    if (is_iso_std && to_ty->kind != TY_BOOL) {
      ptr_convert(&expr);
      if (is_ptr(expr->ty))
        error_tok(expr->tok, "incompatible pointer to integer conversion");
    }
    return new_cast(expr, to_ty);
  }
  error_tok(expr->tok, "invalid assignment");
}

static int int_rank(Type *t) {
  switch (t->kind) {
  case TY_BITINT:
  case TY_BOOL:
  case TY_CHAR:
  case TY_SHORT:    return 0;
  case TY_INT:      return 1;
  case TY_LONG:     return 2;
  case TY_LONGLONG: return 3;
  case TY_INT128:   return 4;
  }
  internal_error();
}

bool is_null_ptr_constant(Node *node) {
  if (node->ty->kind == TY_NULLPTR)
    return true;

  if (node->kind == ND_CAST &&
      node->ty->kind == TY_PTR &&
      is_compatible2(node->ty->base, ty_void))
    node = node->m.lhs;

  if (node->ty->kind == TY_BITINT)
    return is_const_zero_bitint(node);

  int64_t val;
  return is_integer(node->ty) && is_const_expr_strict(node, &val) && val == 0;
}

void int_promotion(Node **node) {
  Type *ty = (*node)->ty;
  int bit_width;

  if (is_bitfield2(*node, &bit_width)) {
    if (ty->kind != TY_BITINT) {
      if (bit_width == (ty_int->size * 8) && ty->is_unsigned)
        ty = ty_uint;
      else if (bit_width <= (ty_int->size * 8))
        ty = ty_int;
    }
    *node = new_cast(*node, ty);
    return;
  }

  if (ty->kind == TY_BITINT)
    return;

  if (ty->size < ty_int->size) {
    *node = new_cast(*node, ty_int);
    return;
  }

  if (ty->size == ty_int->size && int_rank(ty) < int_rank(ty_int)) {
    if (ty->is_unsigned)
      *node = new_cast(*node, ty_uint);
    else
      *node = new_cast(*node, ty_int);
    return;
  }
}

static Type *cond_ptr_conv2(Type *ty1, Type *ty2, Node **cond, Obj **cond_var) {
  if (is_array(ty1)) {
    Type *base = cond_ptr_conv2(ty1->base, ty2->base, cond, cond_var);
    if ((ty1->kind == TY_ARRAY && ty1->size >= 0) || (ty2->kind == TY_ARRAY && ty2->size >= 0)) {
      int64_t alen = (ty1->kind == TY_ARRAY && ty1->size >= 0) ? ty1->array_len : ty2->array_len;
      return base->kind == TY_VLA ? vla_of(base, NULL, alen) : array_of(base, alen);
    }
    int64_t *l1 = get_arr_len(ty1);
    int64_t *l2 = get_arr_len(ty2);
    if (l1 || l2)
      return vla_of(base, NULL, l1 ? *l1 : *l2);
    if (ty1->vla_len_expr || ty2->vla_len_expr)
      return vla_cond_result_len(ty1, ty2, base, cond, cond_var);
    if (ty1->kind == TY_VLA || ty2->kind == TY_VLA) {
      Type *src = (ty1->kind == TY_VLA) ? ty1 : ty2;
      Type *v = vla_of(base, NULL, src->array_len);
      v->vla_len_val = src->vla_len_val;
      return v;
    }

    return array_of(base, -1);
  }
  if (ty1->kind == TY_PTR) {
    Type *newty = rebind_ptr_base(ty1, cond_ptr_conv2(ty1->base, ty2->base, cond, cond_var));
    return add_qual(ty2->qual, newty, NULL);
  }
  if (ty1->kind == TY_FUNC) {
    Type *newty = composite_type(ty1, ty2);
    newty->return_ty = cond_ptr_conv2(ty1->return_ty, ty2->return_ty, cond, cond_var);
    return newty;
  }
  return add_qual(ty2->qual, ty1, NULL);
}

static Type *cond_ptr_conv(Node **lhs, Node **rhs, Node **cond) {
  Type *ty1 = (*lhs)->ty;
  Type *ty2 = (*rhs)->ty;

  if (is_ptr(ty1) && is_ptr(ty2)) {
    if (ty1->kind == TY_NULLPTR && ty2->kind == TY_NULLPTR)
      return ty_nullptr;

    if (ty1->kind == TY_PTR && is_null_ptr_constant(*rhs))
      return ty1;
    if (ty2->kind == TY_PTR && is_null_ptr_constant(*lhs))
      return ty2;

    if (ty1->base->kind == TY_VOID || ty2->base->kind == TY_VOID) {
      if (is_iso_std && (ty1->base->kind == TY_FUNC || ty2->base->kind == TY_FUNC))
        error_tok((*lhs)->tok, "incompatible pointer types in conditional expression");
      QualMask q1 = eff_qual(ty1->base);
      QualMask q2 = eff_qual(ty2->base);
      return pointer_to(add_qual((q1 | q2) & ~Q_ATOMIC, ty_void, NULL));
    }

    if (is_compatible(ty1->base, ty2->base) &&
        (!is_iso_std || (ty1->base->qual & Q_ATOMIC) == (ty2->base->qual & Q_ATOMIC)))
      return pointer_to(cond_ptr_conv2(ty1->base, ty2->base, cond, &(Obj *){0}));

    if (is_iso_std)
      error_tok((*lhs)->tok, "incompatible pointer types in conditional expression");
    return pointer_to(ty_void);
  }

  if (ty1->kind == TY_PTR && (!is_iso_std || is_null_ptr_constant(*rhs)) && int_to_ptr(rhs))
    return ty1;
  if (ty2->kind == TY_PTR && (!is_iso_std || is_null_ptr_constant(*lhs)) && int_to_ptr(lhs))
    return ty2;

  error_tok((is_ptr(ty1) ? *rhs : *lhs)->tok, "invalid operand");
}

static void add_int_type(Node *node) {
  add_type(node);
  if (!is_int_class(node->ty))
    error_tok(node->tok, "invalid operand");
}

static Type *get_common_type(Node **lhs, Node **rhs) {
  Type *ty1 = (*lhs)->ty;
  Type *ty2 = (*rhs)->ty;

  if (!is_numeric(ty1))
    error_tok((*lhs)->tok, "invalid operand");
  if (!is_numeric(ty2))
    error_tok((*rhs)->tok, "invalid operand");

  bool cpx = is_complex(ty1) || is_complex(ty2);
  if (ty1->kind == TY_CLDOUBLE || ty2->kind == TY_CLDOUBLE ||
      (cpx && (ty1->kind == TY_LDOUBLE || ty2->kind == TY_LDOUBLE)))
    return ty_cldouble;
  if (ty1->kind == TY_CDOUBLE || ty2->kind == TY_CDOUBLE ||
      (cpx && (ty1->kind == TY_DOUBLE || ty2->kind == TY_DOUBLE)))
    return ty_cdouble;
  if (cpx)
    return ty_cfloat;

  if (ty1->kind == TY_LDOUBLE || ty2->kind == TY_LDOUBLE)
    return ty_ldouble;
  if (ty1->kind == TY_DOUBLE || ty2->kind == TY_DOUBLE)
    return ty_double;
  if (ty1->kind == TY_FLOAT || ty2->kind == TY_FLOAT)
    return ty_float;

  int_promotion(lhs);
  int_promotion(rhs);
  ty1 = (*lhs)->ty;
  ty2 = (*rhs)->ty;

  int32_t sz1 = bit_size(ty1);
  int32_t sz2 = bit_size(ty2);
  if (sz1 != sz2)
    return sz1 > sz2 ? ty1 : ty2;

  int rnk1 = int_rank(ty1);
  int rnk2 = int_rank(ty2);
  if (rnk1 == rnk2)
    return ty1->is_unsigned ? ty1 : ty2;

  Type *rnk_ty = rnk1 > rnk2 ? ty1 : ty2;

  if (ty1->is_unsigned == ty2->is_unsigned)
    return rnk_ty;

  switch (rnk_ty->kind) {
  case TY_INT:      return ty_uint;
  case TY_LONG:     return ty_ulong;
  case TY_LONGLONG: return ty_ullong;
  case TY_INT128:   return ty_uint128;
  }
  internal_error();
}

static Type *unenum(Type *ty) {
  if (ty->is_enum) {
    switch (ty->kind) {
    case TY_INT:      return ty->is_unsigned ? ty_uint : ty_int;
    case TY_LONG:     return ty->is_unsigned ? ty_ulong : ty_long;
    case TY_LONGLONG: return ty->is_unsigned ? ty_ullong : ty_llong;
    case TY_INT128:   return ty->is_unsigned ? ty_uint128 : ty_int128;
    default: {
      ty = copy_type(ty);
      ty->is_enum = false;
    }
    }
  }
  return ty;
}

static Type *usual_arith_conv(Node **lhs, Node **rhs) {
  Type *ty = unenum(unqual(get_common_type(lhs, rhs)));
  cast_if_not(ty, lhs);
  cast_if_not(ty, rhs);
  return ty;
}

/* C99 §6.3.1.8p1 & Annex G.5.2: preserve real vs complex domain for +, -, *, /
 * so real*complex avoids 0*Inf=NaN and real+/-complex preserves signed zero. */
static Type *usual_arith_conv_cpx(Node **lhs, Node **rhs) {
  Type *lt = unenum(unqual((*lhs)->ty));
  Type *rt = unenum(unqual((*rhs)->ty));
  if (is_complex(lt) != is_complex(rt)) {
    Type *cty = unenum(unqual(get_common_type(lhs, rhs)));
    Type *rty = complex_elem_ty(cty);
    if (is_complex(lt)) {
      cast_if_not(cty, lhs);
      cast_if_not(rty, rhs);
    } else {
      cast_if_not(rty, lhs);
      cast_if_not(cty, rhs);
    }
    return cty;
  }
  return usual_arith_conv(lhs, rhs);
}

void _add_type(Node *node) {
  // Done in wrapper macro
  // if (node->ty)
  // return;

  switch (node->kind) {
  case ND_NUM: {
    node->ty = ty_eval_int;
    return;
  }
  case ND_ADD:
  case ND_SUB: {
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    Node *ptr = node->m.lhs->ty->base ? node->m.lhs
                                      : (node->m.rhs->ty->base ? node->m.rhs : NULL);
    if (ptr)
      node->ty = unqual(ptr->ty);
    else
      node->ty = usual_arith_conv_cpx(&node->m.lhs, &node->m.rhs);
    return;
  }
  case ND_MUL:
  case ND_DIV:
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    node->ty = usual_arith_conv_cpx(&node->m.lhs, &node->m.rhs);
    return;
  case ND_REM:
  case ND_BITAND:
  case ND_BITOR:
  case ND_BITXOR:
    add_int_type(node->m.lhs);
    add_int_type(node->m.rhs);
    node->ty = usual_arith_conv(&node->m.lhs, &node->m.rhs);
    return;
  case ND_POS:
  case ND_NEG:
    add_type(node->m.lhs);
    if (!is_numeric(node->m.lhs->ty))
      error_tok(node->m.lhs->tok, "invalid operand");
    if (is_integer(node->m.lhs->ty))
      int_promotion(&node->m.lhs);
    node->ty = unenum(unqual(node->m.lhs->ty));
    return;
  case ND_ASSIGN:
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    node->m.rhs = assign_cast(node->m.lhs->ty, node->m.rhs);
    node->ty = unqual(node->m.lhs->ty);
    return;
  case ND_EQ:
  case ND_NE:
  case ND_LT:
  case ND_LE:
  case ND_GT:
  case ND_GE: {
    node->ty = ty_eval_int;
    ptr_convert(&node->m.lhs);
    ptr_convert(&node->m.rhs);
    bool is_rel = (node->kind != ND_EQ && node->kind != ND_NE);
    if (is_ptr(node->m.lhs->ty) && is_ptr(node->m.rhs->ty)) {
      if (is_iso_std &&
          node->m.lhs->ty->kind == TY_PTR && node->m.rhs->ty->kind == TY_PTR) {
        Type *lb = node->m.lhs->ty->base;
        Type *rb = node->m.rhs->ty->base;
        bool lfn = (lb->kind == TY_FUNC || lb->kind == TY_FUNC_INCMP);
        bool rfn = (rb->kind == TY_FUNC || rb->kind == TY_FUNC_INCMP);
        if (is_rel) {
          if (lfn || rfn || !is_compatible_unqual_ptr_target(lb, rb))
            error_tok(node->tok, "invalid relational pointer comparison");
        } else if (!is_null_ptr_constant(node->m.lhs) &&
                   !is_null_ptr_constant(node->m.rhs)) {
          bool void_obj = (lb->kind == TY_VOID && !rfn) || (rb->kind == TY_VOID && !lfn);
          if (!void_obj && !is_compatible_unqual_ptr_target(lb, rb))
            error_tok(node->tok, "comparison of distinct pointer types");
        }
      }
      return;
    }
    if (is_ptr(node->m.lhs->ty) && is_int_class(node->m.rhs->ty)) {
      if (is_iso_std && (is_rel || !is_null_ptr_constant(node->m.rhs)))
        error_tok(node->tok, "invalid comparison between pointer and integer");
      int_to_ptr(&node->m.rhs);
      return;
    }
    if (is_ptr(node->m.rhs->ty) && is_int_class(node->m.lhs->ty)) {
      if (is_iso_std && (is_rel || !is_null_ptr_constant(node->m.lhs)))
        error_tok(node->tok, "invalid comparison between pointer and integer");
      int_to_ptr(&node->m.lhs);
      return;
    }
    if (is_rel && (is_complex(node->m.lhs->ty) || is_complex(node->m.rhs->ty)))
      error_tok(node->tok, "invalid operands to relational operator");
    usual_arith_conv(&node->m.lhs, &node->m.rhs);
    return;
  }
  case ND_COMPLEX: {
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    Type *lt = unqual(node->m.lhs->ty);
    Type *rt = unqual(node->m.rhs->ty);
    if (!is_flonum(lt) || !is_flonum(rt))
      error_tok(node->tok, "__builtin_complex requires real floating-point operands");
    Type *ct = usual_arith_conv(&node->m.lhs, &node->m.rhs);
    node->ty = (ct->kind == TY_FLOAT) ? ty_cfloat
             : (ct->kind == TY_LDOUBLE) ? ty_cldouble : ty_cdouble;
    return;
  }
  case ND_REAL:
  case ND_IMAG: {
    add_type(node->m.lhs);
    Type *lt = unqual(node->m.lhs->ty);
    if (is_complex(lt))
      node->ty = complex_elem_ty(lt);
    else if (is_numeric(lt))
      node->ty = lt;
    else
      error_tok(node->tok, "invalid operand to __real__/__imag__");
    return;
  }
  case ND_NOT:
    add_type(node->m.lhs);
    node->ty = ty_eval_int;
    return;
  case ND_LOGOR:
  case ND_LOGAND:
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    node->ty = ty_eval_int;
    return;
  case ND_BITNOT:
    add_int_type(node->m.lhs);
    int_promotion(&node->m.lhs);
    node->ty = unenum(unqual(node->m.lhs->ty));
    return;
  case ND_SHL:
  case ND_SHR:
  case ND_SAR:
    add_int_type(node->m.lhs);
    add_int_type(node->m.rhs);
    if (node->m.rhs->ty->kind == TY_BITINT) {
      if (node->m.rhs->ty->bit_cnt > 64) {
        Node *cn = arena_calloc(&ast_arena, sizeof(Node));
        cn->kind = ND_CAST;
        cn->tok = node->m.rhs->tok;
        cn->m.lhs = node->m.rhs;
        cn->ty = ty_ullong;
        node->m.rhs = cn;
      } else {
        node->m.rhs = new_cast(node->m.rhs, ty_ullong);
      }
    }
    int_promotion(&node->m.lhs);
    node->ty = unenum(unqual(node->m.lhs->ty));
    return;
  case ND_VAR: {
    node->ty = node->m.var->ty;
    return;
  }
  case ND_COND: {
    add_type(node->ctrl.cond);
    Node **lhs = &node->ctrl.then;
    Node **rhs = &node->ctrl.els;
    ptr_convert(lhs);
    ptr_convert(rhs);

    if ((*lhs)->ty->kind == TY_VOID || (*rhs)->ty->kind == TY_VOID) {
      if (is_iso_std && (*lhs)->ty->kind != (*rhs)->ty->kind)
        error_tok(node->tok, "invalid operands to conditional expression");
      node->ty = ty_void;
    } else if (is_ptr((*lhs)->ty) || is_ptr((*rhs)->ty))
      node->ty = unqual(cond_ptr_conv(lhs, rhs, &node->ctrl.cond));
    else if (!is_numeric((*lhs)->ty) &&
             (*lhs)->ty->size >= 0 &&
             is_compatible((*lhs)->ty, (*rhs)->ty))
      node->ty = unqual((*lhs)->ty);
    else
      node->ty = usual_arith_conv(lhs, rhs);
    return;
  }
  case ND_CHAIN:
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    node->ty = node->m.rhs->ty;
    return;
  case ND_COMMA:
    add_type(node->m.lhs);
    if (is_iso_std) {
      ptr_convert(&node->m.rhs);
      node->ty = unqual(node->m.rhs->ty);
    } else {
      add_type(node->m.rhs);
      node->ty = unqual(ptr_decay(node->m.rhs->ty));
    }
    return;
  case ND_MEMBER: {
    add_type(node->m.lhs);
    QualMask mq = node->m.lhs->ty->qual & (Q_CONST | Q_VOLATILE);
    node->ty = mq ? add_qual(mq, node->m.member->ty, NULL) : node->m.member->ty;
    return;
  }
  case ND_ADDR:
    add_type(node->m.lhs);
    node->ty = pointer_to(node->m.lhs->ty);
    return;
  case ND_DEREF:
    add_type(node->m.lhs);
    if (!node->m.lhs->ty->base)
      error_tok(node->tok, "invalid pointer dereference");
    if (is_iso_std && !void_deref_ok_depth && node->m.lhs->ty->base->kind == TY_VOID &&
        (!node->tok || !node->tok->file || !node->tok->file->is_syshdr))
      error_tok(node->tok, "dereferencing 'void *' pointer");

    node->ty = node->m.lhs->ty->base;
    return;
  case ND_FOR:
    if (node->ctrl.cond)
      add_type(node->ctrl.cond);
    add_type(node->ctrl.then);
    if (node->ctrl.for_init)
      add_type(node->ctrl.for_init);
    if (node->ctrl.for_inc)
      add_type(node->ctrl.for_inc);
    return;
  case ND_IF:
    add_type(node->ctrl.cond);
    add_type(node->ctrl.then);
    if (node->ctrl.els)
      add_type(node->ctrl.els);
    return;
  case ND_DO:
  case ND_SWITCH:
    add_type(node->ctrl.cond);
    add_type(node->ctrl.then);
    return;
  case ND_EXPR_STMT: {
    add_type(node->m.lhs);
    return;
  }
  case ND_BLOCK:
    for (Node *n = node->blk.body; n; n = n->next)
      add_type(n);
    break;
  case ND_ALLOCA:
  case ND_ALLOCA_ZINIT:
    add_type(node->m.lhs);
    node->ty = pointer_to(ty_void);
    return;
  case ND_CAS: {
    add_type(node->cas.addr);
    add_type(node->cas.old_val);
    add_type(node->cas.new_val);
    Type *u_addr = unqual(node->cas.addr->ty->base);
    Type *u_old = unqual(node->cas.old_val->ty->base);
    node->cas.new_val = assign_cast(u_addr, node->cas.new_val);

    if (u_addr->size != u_old->size)
      error_tok(node->tok, "argument size match");
    node->ty = ty_bool;
    return;
  }
  case ND_EXCH: {
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    Type *u_lhs = unqual(node->m.lhs->ty->base);
    node->m.rhs = assign_cast(u_lhs, node->m.rhs);
    node->ty = u_lhs;
    return;
  }
  case ND_ATOMIC_RMW: {
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    if (!node->ty)
      node->ty = unqual(node->m.lhs->ty->base);
    return;
  }
  case ND_VA_START:
    add_type(node->m.lhs);
    node->ty = ty_void;
    return;
  case ND_VA_COPY:
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    node->ty = ty_void;
    return;
  case ND_CKD_ARITH:
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    add_type(node->m.target);
    node->ty = ty_bool;
    return;
  case ND_NULL_EXPR:
  case ND_THREAD_FENCE:
  case ND_UNREACHABLE:
  case ND_TRAP: {
    node->ty = ty_void;
    return;
  }
  case ND_CLZ:
  case ND_CTZ:
  case ND_POPCNT:
    add_type(node->m.lhs);
    node->ty = ty_int;
    return;
  case ND_BSWAP:
  case ND_BITREV:
  case ND_ABS:
  case ND_FABS:
  case ND_FSQRT:
  case ND_FLOOR:
  case ND_CEIL:
  case ND_FTRUNC:
  case ND_ROUND:
    add_type(node->m.lhs);
    if (!node->ty)
      node->ty = unqual(node->m.lhs->ty);
    return;
  case ND_ROTL:
  case ND_ROTR:
  case ND_FMIN:
  case ND_FMAX:
  case ND_COPYSIGN:
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    if (!node->ty)
      node->ty = unqual(node->m.lhs->ty);
    return;
  case ND_FMA:
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    add_type(node->m.target);
    if (!node->ty)
      node->ty = unqual(node->m.lhs->ty);
    return;
  case ND_POST_INCDEC:
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    node->ty = unqual(node->m.lhs->ty);
    return;
  case ND_ARITH_ASSIGN: {
    add_type(node->m.lhs);
    add_type(node->m.rhs);
    Type *lt = node->m.lhs->ty;
    Type *rt = node->m.rhs->ty;
    switch (node->arith_kind) {
    case ND_MUL:
    case ND_DIV:
      if (!is_numeric(lt) || !is_numeric(rt))
        error_tok(node->tok, "invalid operands");
      break;
    case ND_REM:
    case ND_BITAND:
    case ND_BITOR:
    case ND_BITXOR:
    case ND_SHL:
    case ND_SHR:
    case ND_SAR:
      if (!is_int_class(lt) || !is_int_class(rt))
        error_tok(node->tok, "invalid operands");
      break;
    default:
      break;
    }
    node->ty = unqual(lt);
    return;
  }
  case ND_STMT_EXPR:
    for (Node *n = node->blk.body; n; n = n->next)
      add_type(n);
    if (node->blk.result)
      node->ty = unqual(ptr_decay(node->blk.result->m.lhs->ty));
    else
      node->ty = ty_void;
    return;
  case ND_FUNCALL: {
    internal_error();
    return;
  }
  }
}
