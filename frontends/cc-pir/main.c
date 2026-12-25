#include "slimcc.h"
#include <fcntl.h>

typedef enum {
  FILE_NONE = 0,
  FILE_C,
  FILE_ASM,
  FILE_ASM_PP,
  FILE_LDARG,
} FileType;

typedef struct {
  const char *arg;
  bool is_def;
} MacroChange;

typedef struct {
  MacroChange *data;
  int32_t capacity;
  int32_t len;
} MacroChangeArr;

StringArray include_paths;
StringArray iquote_paths;
StringArray framework_paths;
StringArray sys_framework_paths;
StringArray display_files;
static int opt_fpic;
static int opt_fpie;
bool opt_reuse_stack = true;
bool opt_g;
bool opt_werror;
StdVer opt_std = STD_C17;
bool is_iso_std;
bool opt_pedantic;
bool opt_strict_iso;
bool opt_fdefer_ts;
bool opt_short_enums;
bool opt_gnu_keywords;
bool opt_gnu89_inline;
bool opt_ms_anon_struct;
bool opt_fake_always_inline;

static StringArray opt_imacros;
static StringArray opt_include;
bool opt_E;
bool opt_dM;
bool opt_P;
static bool opt_M;
static bool opt_MM;
static bool opt_MD;
static bool opt_MG;
static bool opt_MP;
static bool opt_S;
static bool opt_c;
static bool opt_flto;
static bool opt_shared;
static bool opt_relocatable;
static bool opt_rdynamic;
static int opt_whole_program = -1; /* -1 = auto, 0 = off, 1 = on */
static bool opt_verbose;
static bool opt_verbose_noop;
static bool nofork;

bool opt_pthread;
const char *default_as = "pirc";
const char *dumpmachine_str;
const char *opt_isysroot;
const char *opt_pirc;
const char *opt_pir_target = NULL;

const char *pir_default_host_target(void) {
#if defined(__APPLE__)
#  if defined(__aarch64__) || defined(__arm64__)
  return "aarch64-apple-darwin";
#  elif defined(__x86_64__)
  return "x86_64-apple-darwin";
#  endif
#elif defined(__FreeBSD__)
#  if defined(__aarch64__)
  return "aarch64-unknown-freebsd";
#  elif defined(__x86_64__) || defined(__amd64__)
  return "x86_64-unknown-freebsd";
#  elif defined(__riscv) && (__riscv_xlen == 64)
  return "riscv64-unknown-freebsd";
#  elif defined(__i386__)
  return "i386-unknown-freebsd";
#  endif
#elif defined(__OpenBSD__)
#  if defined(__aarch64__)
  return "aarch64-unknown-openbsd";
#  elif defined(__x86_64__) || defined(__amd64__)
  return "x86_64-unknown-openbsd";
#  elif defined(__riscv) && (__riscv_xlen == 64)
  return "riscv64-unknown-openbsd";
#  elif defined(__i386__)
  return "i386-unknown-openbsd";
#  endif
#elif defined(__NetBSD__)
#  if defined(__aarch64__)
  return "aarch64-unknown-netbsd";
#  elif defined(__x86_64__) || defined(__amd64__)
  return "x86_64-unknown-netbsd";
#  elif defined(__i386__)
  return "i386-unknown-netbsd";
#  endif
#elif defined(_WIN32)
#  if defined(_M_ARM64) || defined(__aarch64__)
  return "aarch64-pc-windows-msvc";
#  elif defined(_M_X64) || defined(__x86_64__)
  return "x86_64-pc-windows-msvc";
#  elif defined(_M_IX86) || defined(__i386__)
  return "i386-pc-windows-msvc";
#  endif
#elif defined(__linux__)
#  if defined(__aarch64__)
  return "aarch64-unknown-linux-gnu";
#  elif defined(__x86_64__)
  return "x86_64-unknown-linux-gnu";
#  elif defined(__riscv) && (__riscv_xlen == 64)
  return "riscv64-unknown-linux-gnu";
#  elif defined(__riscv) && (__riscv_xlen == 32)
  return "riscv32-unknown-linux-gnu";
#  elif defined(__powerpc64__) && defined(__LITTLE_ENDIAN__)
  return "powerpc64le-unknown-linux-gnu";
#  elif defined(__powerpc64__)
  return "powerpc64-unknown-linux-gnu";
#  elif defined(__s390x__)
  return "s390x-unknown-linux-gnu";
#  elif defined(__loongarch_lp64)
  return "loongarch64-unknown-linux-gnu";
#  elif defined(__arm__)
  return "armv7-unknown-linux-gnueabihf";
#  elif defined(__i386__)
  return "i386-unknown-linux-gnu";
#  endif
#endif
  return "generic";
}
int opt_pir_opt_level = 2;
const char *opt_pir_caps;
bool opt_fwrapv = false;
bool opt_fp_contract = true;
bool opt_fast_math = false;
bool opt_math_errno = true;
static int opt_math_errno_override = -1;
bool opt_optimize_size = false;
bool opt_no_inline = false;
bool opt_no_builtin = false;
StringArray opt_ld_flags;

static void append_pir_cap(const char *cap) {
  if (!cap || !cap[0]) return;
  if (!opt_pir_caps || !opt_pir_caps[0]) {
    opt_pir_caps = strdup(cap);
  } else {
    opt_pir_caps = format("%s,%s", opt_pir_caps, cap);
  }
}

static bool append_x86_mflag_cap(const char *flag) {
  static const struct {
    const char *flag;
    const char *cap;
  } tbl[] = {
    { "-mpopcnt",          "popcnt" },
    { "-msse4.1",          "sse4.1" },
    { "-msse4.2",          "sse4.2" },
    { "-mbmi",             "bmi1" },
    { "-mbmi2",            "bmi2" },
    { "-mlzcnt",           "lzcnt" },
    { "-mmovbe",           "movbe" },
    { "-mf16c",            "f16c" },
    { "-mpclmul",          "pclmul" },
    { "-mfma",             "fma" },
    { "-mavx2",            "avx2" },
    { "-mavx512f",         "avx512" },
    { "-mavx512bw",        "avx512" },
    { "-mavx512dq",        "avx512" },
    { "-mavx512vl",        "avx512vl" },
    { "-mavx512vnni",      "avx512vnni" },
    { "-mavx512vpopcntdq", "avx512vpopcntdq" },
    { "-mavxvnni",         "avxvnni" },
  };
  for (size_t idx = 0; idx < sizeof(tbl) / sizeof(tbl[0]); idx++) {
    if (!strcmp(flag, tbl[idx].flag)) {
      append_pir_cap(tbl[idx].cap);
      return true;
    }
  }
  return false;
}

static void append_march_pir_caps(const char *arch) {
  if (!strcmp(arch, "native")) {
    append_pir_cap("native");
  } else if (!strcmp(arch, "icelake-client") || !strcmp(arch, "icelake-server") ||
             !strcmp(arch, "tigerlake") || !strcmp(arch, "rocketlake") ||
             !strcmp(arch, "sapphirerapids") || !strcmp(arch, "emeraldrapids") ||
             !strcmp(arch, "graniterapids") || !strcmp(arch, "znver4") ||
             !strcmp(arch, "znver5")) {
    append_pir_cap("x86-64-v4");
    append_pir_cap("avx512vnni");
    append_pir_cap("avx512vpopcntdq");
  } else if (!strcmp(arch, "x86-64-v4") || !strcmp(arch, "skylake-avx512") ||
             !strcmp(arch, "cascadelake")) {
    append_pir_cap("x86-64-v4");
  } else if (!strcmp(arch, "alderlake") || !strcmp(arch, "raptorlake") ||
             !strcmp(arch, "meteorlake") || !strcmp(arch, "arrowlake") ||
             !strcmp(arch, "lunarlake")) {
    append_pir_cap("x86-64-v3");
    append_pir_cap("avxvnni");
  } else if (!strcmp(arch, "x86-64-v3") || !strcmp(arch, "haswell") ||
             !strcmp(arch, "broadwell") || !strcmp(arch, "skylake") ||
             !strcmp(arch, "kabylake") || !strcmp(arch, "coffeelake") ||
             !strcmp(arch, "znver1") || !strcmp(arch, "znver2") ||
             !strcmp(arch, "znver3")) {
    append_pir_cap("x86-64-v3");
  } else if (!strcmp(arch, "x86-64-v2") || !strcmp(arch, "nehalem") ||
             !strcmp(arch, "westmere") || !strcmp(arch, "sandybridge") ||
             !strcmp(arch, "ivybridge")) {
    append_pir_cap("x86-64-v2");
  }
}
PirTargetInfo pir_tinfo;

static void copy_field(char *dst, size_t cap, const char *val) {
  size_t n = strlen(val);
  if (n >= cap) n = cap - 1;
  memcpy(dst, val, n);
  dst[n] = '\0';
}

void pir_init_target_info(void) {
  static const char *last_target = NULL;
  static const char *last_pirc = NULL;
  static const char *last_caps = NULL;
  const char *pirc_bin = (opt_pirc && opt_pirc[0]) ? opt_pirc : default_as;
  if (!pirc_bin || !pirc_bin[0])
    pirc_bin = "pirc";
  if (pir_tinfo.loaded && last_target == opt_pir_target && last_pirc == pirc_bin &&
      last_caps == opt_pir_caps)
    return;

  memset(&pir_tinfo, 0, sizeof(pir_tinfo));
  last_target = opt_pir_target;
  last_pirc = pirc_bin;
  last_caps = opt_pir_caps;

  int pfd[2];
  if (pipe(pfd) != 0)
    goto fallback;

  pid_t pid = fork();
  if (pid < 0) {
    close(pfd[0]);
    close(pfd[1]);
    goto fallback;
  }
  if (pid == 0) {
    close(pfd[0]);
    dup2(pfd[1], STDOUT_FILENO);
    close(pfd[1]);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      dup2(devnull, STDERR_FILENO);
      close(devnull);
    }
    const char *argv_q[7];
    int k = 0;
    argv_q[k++] = pirc_bin;
    if (opt_pir_target && opt_pir_target[0]) {
      argv_q[k++] = "--target";
      argv_q[k++] = opt_pir_target;
    }
    if (opt_pir_caps && opt_pir_caps[0]) {
      argv_q[k++] = "--caps";
      argv_q[k++] = opt_pir_caps;
    }
    argv_q[k++] = "--print-target-info";
    argv_q[k] = NULL;
    execvp(pirc_bin, (char *const *)argv_q);
    _exit(127);
  }

  close(pfd[1]);
  FILE *fp = fdopen(pfd[0], "r");
  char line[256];
  bool got_arch = false;
  if (fp) {
    while (fgets(line, sizeof(line), fp)) {
      size_t len = strlen(line);
      while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        line[--len] = '\0';
      char *eq = strchr(line, '=');
      if (!eq) continue;
      *eq = '\0';
      const char *key = line;
      const char *val = eq + 1;
      if (!strcmp(key, "triple"))             copy_field(pir_tinfo.canon_triple, sizeof(pir_tinfo.canon_triple), val);
      else if (!strcmp(key, "arch"))          { copy_field(pir_tinfo.arch, sizeof(pir_tinfo.arch), val); got_arch = true; }
      else if (!strcmp(key, "os"))            copy_field(pir_tinfo.os, sizeof(pir_tinfo.os), val);
      else if (!strcmp(key, "abi"))           copy_field(pir_tinfo.abi, sizeof(pir_tinfo.abi), val);
      else if (!strcmp(key, "obj_format"))    copy_field(pir_tinfo.obj_format, sizeof(pir_tinfo.obj_format), val);
      else if (!strcmp(key, "pal"))           copy_field(pir_tinfo.pal, sizeof(pir_tinfo.pal), val);
      else if (!strcmp(key, "sym_prefix"))    copy_field(pir_tinfo.sym_prefix, sizeof(pir_tinfo.sym_prefix), val);
      else if (!strcmp(key, "ptr_bytes"))     pir_tinfo.ptr_bytes = atoi(val);
      else if (!strcmp(key, "ptr_align"))     pir_tinfo.ptr_align = atoi(val);
      else if (!strcmp(key, "endian"))        pir_tinfo.is_big_endian = (strcmp(val, "big") == 0);
      else if (!strcmp(key, "c_int_bytes"))   pir_tinfo.c_int_bytes = atoi(val);
      else if (!strcmp(key, "c_long_bytes"))  pir_tinfo.c_long_bytes = atoi(val);
      else if (!strcmp(key, "va_list_size"))  pir_tinfo.va_list_size = atoi(val);
      else if (!strcmp(key, "va_list_align")) pir_tinfo.va_list_align = atoi(val);
      else if (!strcmp(key, "max_int_bits"))  pir_tinfo.max_int_bits = atoi(val);
      else if (!strcmp(key, "max_simd_bits")) pir_tinfo.max_simd_bits = atoi(val);
      else if (!strcmp(key, "has_hw_fp"))     pir_tinfo.has_hw_fp = (atoi(val) != 0);
      else if (!strcmp(key, "has_hw_div"))    pir_tinfo.has_hw_div = (atoi(val) != 0);
      else if (!strcmp(key, "has_hw_fma"))    pir_tinfo.has_hw_fma = (atoi(val) != 0);
    }
    fclose(fp);
  } else {
    close(pfd[0]);
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  if (WIFEXITED(st) && WEXITSTATUS(st) == 0 && got_arch) {
    pir_tinfo.loaded = true;
    if ((!opt_pir_target || !opt_pir_target[0]) && pir_tinfo.canon_triple[0]) {
      opt_pir_target = pir_tinfo.canon_triple;
      last_target = opt_pir_target;
    }
    if (pir_tinfo.canon_triple[0])
      dumpmachine_str = pir_tinfo.canon_triple;
    return;
  }

fallback:
  if (!opt_pir_target || !opt_pir_target[0]) {
    opt_pir_target = pir_default_host_target();
    last_target = opt_pir_target;
  }
  if (opt_pir_target && opt_pir_target[0])
    dumpmachine_str = opt_pir_target;
}

static bool pir_target_accepts_elf_ld_flags(void) {
  if (pir_tinfo.loaded) {
    if (strcmp(pir_tinfo.os, "macos") == 0 ||
        strcmp(pir_tinfo.obj_format, "macho") == 0 ||
        strcmp(pir_tinfo.obj_format, "coff") == 0)
      return false;
    return true;
  }
  if (opt_pir_target && opt_pir_target[0]) {
    if (strstr(opt_pir_target, "darwin") || strstr(opt_pir_target, "macos") ||
        strstr(opt_pir_target, "windows") || strstr(opt_pir_target, "mingw"))
      return false;
    return true;
  }
  return false;
}
static bool pir_default_char_is_unsigned(void) {
  if (pir_tinfo.loaded) {
    const char *a = pir_tinfo.arch;
    const char *o = pir_tinfo.os;
    if (!strcmp(o, "macos") || !strcmp(o, "windows"))
      return false;
    return !strcmp(a, "aarch64") ||
           !strcmp(a, "armv7") ||
           !strcmp(a, "thumbv7em") ||
           !strcmp(a, "thumbv6m") ||
           !strcmp(a, "riscv64") ||
           !strncmp(a, "riscv32", 7) ||
           !strcmp(a, "powerpc64le") ||
           !strcmp(a, "powerpc") ||
           !strcmp(a, "s390x");
  }
  return false;
}

static int opt_char_signedness; /* 0 = target default, -1 = signed, 1 = unsigned */

static StringArray asm_pp_args;
static bool opt_emit_pir;
static const char *opt_MF;
static const char *opt_MT;
static const char *opt_o;

static StringArray ld_paths;
static StringArray sysincl_paths;
static StringArray dep_files;
static StringArray tmpfiles;
static const char *tmp_folder;
static MacroChangeArr macrodefs;
static int incl_cnt;
static int fw_user_cnt;

static bool is_fork_child;
char *argv0;

static void cc1(const char *input_file, const char *output);

#if defined(USE_ASAN)
__attribute__((visibility("default"))) const char *__asan_default_options(void) {
  return "detect_leaks=0:exitcode=2";
}
#endif

#if defined(USE_UBSAN)
__attribute__((visibility("default"))) const char *__ubsan_default_options(void) {
  return "print_stacktrace=1:exitcode=3";
}
#endif

static void version(void) {
  puts("slimcc version 0.0");
}

static bool startswith(const char *arg, const char **p, const char *str) {
  size_t len = strlen(str);
  if (!strncmp(arg, str, len)) {
    *p = arg + len;
    return true;
  }
  return false;
}

static bool take_arg(char **argv, int *i, const char **arg, const char *opt) {
  if (strcmp(argv[*i], opt))
    return false;
  *i += 1;
  if (argv[*i]) {
    *arg = argv[*i];
    return true;
  }
  fprintf(stderr, "missing argument to %s\n", opt);
  exit(1);
}

static bool take_arg_s(char **argv, int *i, const char **p, const char *str) {
  return take_arg(argv, i, p, str) || startswith(argv[*i], p, str);
}

void add_include_path(StringArray *arr, const char *path) {
  size_t orig_len = strlen(path);
  size_t len = orig_len;

  while (len > 1 && path[len - 1] == '/')
    len--;

  for (int i = 0; i < arr->len; i++) {
    const char *s2 = arr->data[i];
    if (!strncmp(s2, path, len) && s2[len] == '\0')
      return;
  }

  if (len != orig_len)
    path = strndup(path, len);

  strarray_push(arr, path);
}

static FileType parse_opt_x(const char *s) {
  if (!strcmp(s, "c"))
    return FILE_C;
  if (!strcmp(s, "assembler"))
    return FILE_ASM;
  if (!strcmp(s, "assembler-with-cpp"))
    return FILE_ASM_PP;
  if (!strcmp(s, "none"))
    return FILE_NONE;
  error("<command line>: unknown argument for -x: %s", s);
}

static bool set_bool(const char *p, bool val, const char *str, bool *opt) {
  if (!strcmp(p, str)) {
    *opt = val;
    return true;
  }
  return false;
}

static bool set_true(const char *p, const char *str, bool *opt) {
  return set_bool(p, true, str, opt);
}

static void set_std(bool is_iso, const char *arg) {
  char *end;
  int val = strtoul(arg, &end, 10);

  if (end - arg == 2 && *end == '\0') {
    is_iso_std = is_iso;

    switch (val) {
    case 89:
    case 90: opt_std = STD_C89; return;
    case 99: opt_std = STD_C99; return;
    case 11: opt_std = STD_C11; return;
    case 17:
    case 18: opt_std = STD_C17; return;
    case 23: opt_std = STD_C23; return;
    case 29: opt_std = STD_C2Y; return;
    }
  }
  error("unknown c standard");
}

static void set_std_iso(const char *arg) {
  char *end;
  int val = strtoul(arg, &end, 10);

  if (end != arg && *end == '\0') {
    is_iso_std = true;

    switch (val) {
    case 1990:   opt_std = STD_C89; return;
    case 199409: opt_std = STD_C94; return;
    case 1999:   opt_std = STD_C99; return;
    case 2011:   opt_std = STD_C11; return;
    case 2017:
    case 2018:   opt_std = STD_C17; return;
    case 2024:   opt_std = STD_C23; return;
    }
  }
  error("unknown c standard");
}

static void macrochange_push(MacroChangeArr *arr, const char *arg, bool is_def) {
  if (arr->len == arr->capacity)
    GrowArr(arr->data, &arr->capacity);

  MacroChange *m = &arr->data[arr->len++];
  m->arg = arg;
  m->is_def = is_def;
}

static void cli_macros(void) {
  if (is_iso_std)
    define_macro("__STRICT_ANSI__", "1");

  switch (opt_std) {
  case STD_C94: define_macro("__STDC_VERSION__", "199409L"); break;
  case STD_C99: define_macro("__STDC_VERSION__", "199901L"); break;
  case STD_C11: define_macro("__STDC_VERSION__", "201112L"); break;
  case STD_C17: define_macro("__STDC_VERSION__", "201710L"); break;
  case STD_C23: define_macro("__STDC_VERSION__", "202311L"); break;
  case STD_C2Y: define_macro("__STDC_VERSION__", "202400L"); break;
  }

  if (opt_std >= STD_C99)
    define_macro("__GNUC_STDC_INLINE__", "1");

  if (opt_std >= STD_C11) {
    define_macro("__STDC_UTF_16__", "1");
    define_macro("__STDC_UTF_32__", "1");
  }

  define_macro("__STDC_DEFER_TS25755__", opt_fdefer_ts ? "2" : "1");

  if (opt_pthread)
    define_macro("_REENTRANT", "1");

  if (opt_fpic == 1) {
    define_macro("__pic__", "1");
    define_macro("__PIC__", "1");
  } else if (opt_fpic == 2) {
    define_macro("__pic__", "2");
    define_macro("__PIC__", "2");
  } else if (opt_fpie == 1) {
    define_macro("__pic__", "1");
    define_macro("__PIC__", "1");
    define_macro("__pie__", "1");
    define_macro("__PIE__", "1");
  } else if (opt_fpie == 2) {
    define_macro("__pic__", "2");
    define_macro("__PIC__", "2");
    define_macro("__pie__", "2");
    define_macro("__PIE__", "2");
  }

  if (ty_pchar->is_unsigned)
    define_macro("__CHAR_UNSIGNED__", "1");

  if (opt_pir_opt_level > 0)
    define_macro("__OPTIMIZE__", "1");
  if (opt_optimize_size)
    define_macro("__OPTIMIZE_SIZE__", "1");
  if (opt_pir_opt_level == 0 || opt_no_inline)
    define_macro("__NO_INLINE__", "1");
  if (opt_fast_math) {
    define_macro("__FAST_MATH__", "1");
    define_macro("__FINITE_MATH_ONLY__", "1");
  }

  for (int i = 0; i < macrodefs.len; i++) {
    MacroChange *m = &macrodefs.data[i];
    if (m->is_def)
      define_macro_cli(m->arg);
    else
      undef_macro(m->arg);
  }
}

static char *quote_makefile(const char *s) {
  char *buf = calloc(1, strlen(s) * 2 + 1);

  for (int i = 0, j = 0; s[i]; i++) {
    switch (s[i]) {
    case '$':
      buf[j++] = '$';
      buf[j++] = '$';
      break;
    case '#':
      buf[j++] = '\\';
      buf[j++] = '#';
      break;
    case ' ':
    case '\t':
      for (int k = i - 1; k >= 0 && s[k] == '\\'; k--)
        buf[j++] = '\\';
      buf[j++] = '\\';
      buf[j++] = s[i];
      break;
    default: {
      buf[j++] = s[i];
      break;
    }
    }
  }
  return buf;
}

static void build_incl_paths(const char *opt_B, bool opt_nostdinc, StringArray *isystem,
                             StringArray *idirafter) {
  if (opt_B)
    add_include_path(&sysincl_paths, opt_B);

  for (int i = 0; i < isystem->len; i++)
    add_include_path(&sysincl_paths, isystem->data[i]);

  if (!opt_nostdinc)
    platform_stdinc_paths(&sysincl_paths);

  for (int i = 0; i < idirafter->len; i++)
    add_include_path(&sysincl_paths, idirafter->data[i]);

  // Filter system directories passed as -I
  for (int i = 0; i < include_paths.len; i++) {
    bool match = false;
    for (int j = 0; j < sysincl_paths.len; j++)
      if ((match = !strcmp(sysincl_paths.data[j], include_paths.data[i])))
        break;
    if (!match)
      include_paths.data[incl_cnt++] = include_paths.data[i];
  }
  include_paths.len = incl_cnt;

  for (int i = 0; i < sysincl_paths.len; i++)
    strarray_push(&include_paths, sysincl_paths.data[i]);

  fw_user_cnt = framework_paths.len;
  for (int i = 0; i < sys_framework_paths.len; i++)
    strarray_push(&framework_paths, sys_framework_paths.data[i]);
}

static void build_ld_paths(const char *opt_B, StringArray *paths) {
  if (opt_B)
    strarray_push(&ld_paths, opt_B);

  for (int i = 0; i < paths->len; i++)
    strarray_push(&ld_paths, paths->data[i]);

  platform_search_dirs(&ld_paths);
}

static void check_wl_whole_program_flags(const char *wl_arg) {
  const char *p = wl_arg;
  while (p && *p) {
    const char *comma = strchr(p, ',');
    size_t len = comma ? (size_t)(comma - p) : strlen(p);
    if ((len == 7 && memcmp(p, "-shared", 7) == 0) ||
        (len == 11 && memcmp(p, "-dynamiclib", 11) == 0) ||
        (len == 7 && memcmp(p, "-bundle", 7) == 0)) {
      opt_shared = true;
    } else if ((len == 2 && memcmp(p, "-r", 2) == 0) ||
               (len == 13 && memcmp(p, "--relocatable", 13) == 0)) {
      opt_relocatable = true;
    } else if ((len == 15 && memcmp(p, "-export-dynamic", 15) == 0) ||
               (len == 16 && memcmp(p, "--export-dynamic", 16) == 0) ||
               (len == 15 && memcmp(p, "-export_dynamic", 15) == 0)) {
      opt_rdynamic = true;
    }
    if (!comma)
      break;
    p = comma + 1;
  }
}

static int parse_args(int argc, char **argv, StringArray *input_args) {
  const char *opt_B = NULL;
  bool opt_nostdinc = false;
  bool opt_dumpmachine = false;
  bool opt_print_search_dirs = false;
  bool has_gnu_keywords_option = false;
  int non_input_cnt = 0;

  StringArray libpaths = {0};
  StringArray isystem = {0};
  StringArray idirafter = {0};
  StringArray elf_ld_flags = {0};

  const char *arg;
  for (int i = 1; i < argc; i++) {
    if (*argv[i] == '\0')
      continue;

    if (*argv[i] != '-' || argv[i][1] == '\0') {
      strarray_push(input_args, argv[i]);
      continue;
    }

    if (!strcmp(argv[i], "-###")) {
      opt_verbose_noop = opt_verbose = true;
      continue;
    }

    if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose")) {
      opt_verbose = true;
      continue;
    }

    if (!strcmp(argv[i], "--help")) {
      puts("slimcc [ -o <path> ] <file>");
      exit(0);
    }

    if (!strcmp(argv[i], "--version")) {
      version();
      exit(0);
    }

    if (!strcmp(argv[i], "-dumpmachine")) {
      opt_dumpmachine = true;
      continue;
    }

    if (!strcmp(argv[i], "-print-search-dirs") ||
        !strcmp(argv[i], "--print-search-dirs")) {
      opt_print_search_dirs = true;
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-o")) {
      opt_o = arg;
      continue;
    }

    if (!strcmp(argv[i], "-S")) {
      opt_S = true;
      continue;
    }

    if (!strcmp(argv[i], "-c")) {
      opt_c = true;
      continue;
    }

    if (!strcmp(argv[i], "-E")) {
      opt_E = true;
      continue;
    }

    if (!strcmp(argv[i], "-P")) {
      opt_P = true;
      continue;
    }

    if (!strcmp(argv[i], "-dM")) {
      opt_dM = true;
      continue;
    }

    if (take_arg_s(argv, &i, &opt_B, "-B"))
      continue;

    if (take_arg_s(argv, &i, &arg, "-I")) {
      add_include_path(&include_paths, arg);
      strarray_push(&asm_pp_args, "-I");
      strarray_push(&asm_pp_args, arg);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-isystem")) {
      strarray_push(&isystem, arg);
      strarray_push(&asm_pp_args, "-isystem");
      strarray_push(&asm_pp_args, arg);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-idirafter")) {
      strarray_push(&idirafter, arg);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-iquote")) {
      add_include_path(&iquote_paths, arg);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-D")) {
      macrochange_push(&macrodefs, arg, true);
      strarray_push(&asm_pp_args, "-D");
      strarray_push(&asm_pp_args, arg);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-U")) {
      macrochange_push(&macrodefs, arg, false);
      strarray_push(&asm_pp_args, "-U");
      strarray_push(&asm_pp_args, arg);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-imacros")) {
      strarray_push(&opt_imacros, arg);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-include")) {
      strarray_push(&opt_include, arg);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-x")) {
      strarray_push(input_args, "-x");
      strarray_push(input_args, arg);
      non_input_cnt += 2;
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-L")) {
      strarray_push(&libpaths, arg);
      continue;
    }

    if (startswith(argv[i], &arg, "-Wa,"))
      continue;

    if (startswith(argv[i], &arg, "-Wl,")) {
      check_wl_whole_program_flags(arg);
      strarray_push(input_args, argv[i]);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-l")) {
      strarray_push(input_args, format("-l%s", arg));
      continue;
    }

    if (take_arg(argv, &i, &arg, "-Xlinker")) {
      strarray_push(input_args, "-Xlinker");
      strarray_push(input_args, arg);
      non_input_cnt += 1;
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-z")) {
      strarray_push(input_args, format("-Wl,-z,%s", arg));
      continue;
    }

    if (take_arg(argv, &i, &arg, "-arch")) {
      if (!strcmp(arg, "arm64") || !strcmp(arg, "aarch64"))
        opt_pir_target = "aarch64-apple-darwin";
      else if (!strcmp(arg, "x86_64") || !strcmp(arg, "amd64"))
        opt_pir_target = "x86_64-apple-darwin";
      else
        error("unsupported -arch: %s", arg);
      continue;
    }

    if (!strcmp(argv[i], "-dynamiclib") ||
        !strcmp(argv[i], "-bundle") ||
        !strcmp(argv[i], "-flat_namespace") ||
        !strcmp(argv[i], "-twolevel_namespace") ||
        !strcmp(argv[i], "-single_module") ||
        !strcmp(argv[i], "-keep_private_externs")) {
      if (!strcmp(argv[i], "-dynamiclib") || !strcmp(argv[i], "-bundle"))
        opt_shared = true;
      strarray_push(&opt_ld_flags, argv[i]);
      continue;
    }

    if (!strcmp(argv[i], "-dead_strip")) {
      strarray_push(&opt_ld_flags, "-Wl,-dead_strip");
      continue;
    }

    if (take_arg(argv, &i, &arg, "-install_name") ||
        take_arg(argv, &i, &arg, "-compatibility_version") ||
        take_arg(argv, &i, &arg, "-current_version") ||
        take_arg(argv, &i, &arg, "-undefined") ||
        take_arg(argv, &i, &arg, "-framework")) {
      strarray_push(&opt_ld_flags, argv[i - 1]);
      strarray_push(&opt_ld_flags, arg);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-F")) {
      strarray_push(&opt_ld_flags, "-F");
      strarray_push(&opt_ld_flags, arg);
      add_include_path(&framework_paths, arg);
      continue;
    }

    if (take_arg(argv, &i, &arg, "-iframework")) {
      add_include_path(&sys_framework_paths, arg);
      continue;
    }

    if (take_arg(argv, &i, &arg, "-rpath")) {
      strarray_push(&opt_ld_flags, format("-Wl,-rpath,%s", arg));
      continue;
    }

    if (!strcmp(argv[i], "-s"))
      continue;

    if (!strcmp(argv[i], "-M")) {
      opt_M = true;
      continue;
    }

    if (!strcmp(argv[i], "-MM")) {
      opt_M = opt_MM = true;
      continue;
    }

    if (!strcmp(argv[i], "-MD")) {
      opt_MD = true;
      continue;
    }

    if (!strcmp(argv[i], "-MMD")) {
      opt_MD = opt_MM = true;
      continue;
    }

    if (startswith(argv[i], &arg, "-Wp,-MD,")) {
      opt_MD = true;
      opt_MF = arg;
      continue;
    }

    if (startswith(argv[i], &arg, "-Wp,-MMD,")) {
      opt_MD = opt_MM = true;
      opt_MF = arg;
      continue;
    }

    if (!strcmp(argv[i], "-MG")) {
      opt_MG = true;
      continue;
    }

    if (!strcmp(argv[i], "-MP")) {
      opt_MP = true;
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-MF")) {
      opt_MF = arg;
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-MT") || startswith(argv[i], &arg, "-Wp,-MT,")) {
      if (opt_MT == NULL)
        opt_MT = arg;
      else
        opt_MT = format("%s %s", opt_MT, arg);
      continue;
    }

    if (take_arg_s(argv, &i, &arg, "-MQ") || startswith(argv[i], &arg, "-Wp,-MQ,")) {
      if (opt_MT == NULL)
        opt_MT = quote_makefile(arg);
      else
        opt_MT = format("%s %s", opt_MT, quote_makefile(arg));
      continue;
    }

    if (startswith(argv[i], &arg, "-g")) {
      opt_g = strcmp(arg, "0");
      continue;
    }

    if (startswith(argv[i], &arg, "-O")) {
      switch (*arg) {
      case '0':
        opt_pir_opt_level = 0;
        opt_optimize_size = false;
        opt_fast_math = false;
        break;
      case '1':
      case 'g':
        opt_pir_opt_level = 1;
        opt_optimize_size = false;
        break;
      case 's':
      case 'z':
        opt_pir_opt_level = 2;
        opt_optimize_size = true;
        break;
      case '\0':
      case '2':
        opt_pir_opt_level = 2;
        opt_optimize_size = false;
        break;
      case '3':
        opt_pir_opt_level = 3;
        opt_optimize_size = false;
        break;
      case 'f':
        opt_pir_opt_level = 3;
        opt_optimize_size = false;
        if (!strcmp(arg, "fast"))
          opt_fast_math = true;
        break;
      }
      continue;
    }

    if (!strcmp(argv[i], "--emit-pir")) {
      opt_emit_pir = true;
      continue;
    }
    if (!strcmp(argv[i], "--whole-program")) {
      opt_whole_program = 1;
      continue;
    }
    if (take_arg_s(argv, &i, &arg, "-isysroot")) {
      opt_isysroot = arg;
      continue;
    }
    if (startswith(argv[i], &arg, "--pirc=") || startswith(argv[i], &arg, "-fpirc=")) {
      opt_pirc = arg;
      continue;
    }
    if (take_arg(argv, &i, &arg, "--pirc")) {
      opt_pirc = arg;
      continue;
    }
    if (startswith(argv[i], &arg, "--target=") || take_arg(argv, &i, &arg, "--target") ||
        take_arg(argv, &i, &arg, "-target")) {
      opt_pir_target = arg;
      continue;
    }
    if (startswith(argv[i], &arg, "--caps=") || take_arg(argv, &i, &arg, "--caps")) {
      append_pir_cap(arg);
      continue;
    }
    if (append_x86_mflag_cap(argv[i])) {
      continue;
    }
    if (startswith(argv[i], &arg, "-march=")) {
      append_march_pir_caps(arg);
      continue;
    }

    if (!strcmp(argv[i], "-ansi")) {
      set_std(true, "89");
      continue;
    }

    if (startswith(argv[i], &arg, "-std=") ||
        startswith(argv[i], &arg, "--std=") ||
        take_arg(argv, &i, &arg, "--std")) {
      if (startswith(arg, &arg, "c"))
        set_std(true, arg);
      else if (startswith(arg, &arg, "gnu"))
        set_std(false, arg);
      else if (startswith(arg, &arg, "iso9899:"))
        set_std_iso(arg);
      else
        error("unknown c standard");
      continue;
    }

    if (!strcmp(argv[i], "--tmpflagstdgnu2y")) {
      set_std(false, "29");
      continue;
    }

    if (startswith(argv[i], &arg, "-f")) {
      bool b = !startswith(arg, &arg, "no-");

      if (set_bool(arg, b, "short-enums", &opt_short_enums) ||
          set_bool(arg, b, "gnu89-inline", &opt_gnu89_inline) ||
          set_bool(arg, b, "strict-iso", &opt_strict_iso) ||
          set_bool(arg, b, "wrapv", &opt_fwrapv) ||
          set_bool(arg, b, "fast-math", &opt_fast_math) ||
          set_bool(arg, b, "unsafe-math-optimizations", &opt_fast_math))
        continue;

      if (!strcmp(arg, "math-errno")) {
        opt_math_errno_override = b ? 1 : 0;
        continue;
      }

      if (!strcmp(arg, "whole-program")) {
        opt_whole_program = b ? 1 : 0;
        continue;
      }

      if (!strcmp(arg, "inline")) {
        opt_no_inline = !b;
        continue;
      }

      if (!strcmp(arg, "builtin")) {
        opt_no_builtin = !b;
        continue;
      }

      if (!strcmp(arg, "freestanding")) {
        if (b) opt_no_builtin = true;
        continue;
      }

      if (set_bool(arg, b, "ms-anon-struct", &opt_ms_anon_struct) ||
          set_bool(arg, b, "ms-anonymous-structs", &opt_ms_anon_struct))
        continue;

      if (!strcmp(arg, "asm") || !strcmp(arg, "gnu-keywords")) {
        opt_gnu_keywords = b;
        has_gnu_keywords_option = true;
        continue;
      }

      if (!strcmp(arg, "pic")) {
        opt_fpic = 1 * b, opt_fpie = 0;
        continue;
      }
      if (!strcmp(arg, "PIC")) {
        opt_fpic = 2 * b, opt_fpie = 0;
        continue;
      }
      if (!strcmp(arg, "pie")) {
        opt_fpic = 0, opt_fpie = 1 * b;
        continue;
      }
      if (!strcmp(arg, "PIE")) {
        opt_fpic = 0, opt_fpie = 2 * b;
        continue;
      }

      // These options are ignored for PIR output.
      if (!strcmp(arg, "common") ||
          !strcmp(arg, "plt") ||
          !strcmp(arg, "function-sections") ||
          !strcmp(arg, "data-sections") ||
          !strcmp(arg, "emulated-tls") ||
          !strncmp(arg, "align-functions", 15) ||
          !strcmp(arg, "strict-aliasing") ||
          !strcmp(arg, "strict-overflow") ||
          !strcmp(arg, "unroll-loops") ||
          !strcmp(arg, "omit-frame-pointer"))
        continue;

      // -f only options
      if (b) {
        if (set_true(arg, "defer-ts", &opt_fdefer_ts))
          continue;

        if (!strcmp(arg, "signed-char")) {
          opt_char_signedness = -1;
          continue;
        }
        if (!strcmp(arg, "unsigned-char")) {
          opt_char_signedness = 1;
          continue;
        }

        if (startswith(arg, &arg, "stack-reuse=")) {
          opt_reuse_stack = !strcmp(arg, "all");
          continue;
        }

        if (set_true(arg, "fake-always-inline", &opt_fake_always_inline))
          continue;

        if (!strcmp(arg, "disable-visibility") ||
            startswith(arg, &arg, "visibility="))
          continue;
      }
    }

    if (argv[i][0] == '-') {
      arg = (argv[i][1] == '-') ? &argv[i][2] : &argv[i][1];

      if (set_true(arg, "pthread", &opt_pthread))
        continue;

      if (!strcmp(arg, "shared")) {
        opt_shared = true;
        strarray_push(&opt_ld_flags, "-shared");
        continue;
      }

      if (!strcmp(arg, "rdynamic") ||
          !strcmp(arg, "static") ||
          !strcmp(arg, "pie") ||
          !strcmp(arg, "no-pie")) {
        if (!strcmp(arg, "rdynamic"))
          opt_rdynamic = true;
        strarray_push(&elf_ld_flags, argv[i]);
        continue;
      }

      if (!strcmp(arg, "r") ||
          !strcmp(arg, "static-pie") ||
          !strcmp(arg, "static-libgcc") ||
          !strcmp(arg, "nopie") ||
          !strcmp(arg, "pipe")) {
        if (!strcmp(arg, "r"))
          opt_relocatable = true;
        continue;
      }
    }

    if (!strcmp(argv[i], "-nostdinc")) {
      opt_nostdinc = true;
      continue;
    }

    if (!strcmp(argv[i], "-nostartfiles") ||
        !strcmp(argv[i], "-nodefaultlibs") ||
        !strcmp(argv[i], "-nolibc") ||
        !strcmp(argv[i], "-nostdlib"))
      continue;

    if (set_bool(argv[i], true, "-Werror", &opt_werror) ||
        set_bool(argv[i], false, "-Wno-error", &opt_werror))
      continue;

    if (startswith(argv[i], &arg, "-W")) {
      if (strchr(arg, ','))
        error("unknown argument: %s", argv[i]);
      continue;
    }

    if (!strcmp(argv[i], "-flto") || startswith(argv[i], &arg, "-flto=")) {
      opt_flto = true;
      continue;
    }
    if (!strcmp(argv[i], "-fno-lto")) {
      opt_flto = false;
      continue;
    }

    if (startswith(argv[i], &arg, "-ffp-contract=")) {
      opt_fp_contract = (strcmp(arg, "off") != 0);
      continue;
    }
    // These options are ignored for now.
    if (startswith(argv[i], &arg, "-march=") ||
        startswith(argv[i], &arg, "-mcpu=") ||
        startswith(argv[i], &arg, "-mtune=") ||
        startswith(argv[i], &arg, "-mmacosx-version-min=") ||
        startswith(argv[i], &arg, "-miphoneos-version-min=") ||
        startswith(argv[i], &arg, "-mbranch-protection=") ||
        startswith(argv[i], &arg, "-mcmodel=") ||
        startswith(argv[i], &arg, "-fdiagnostics-color") ||
        startswith(argv[i], &arg, "-fstack-protector") ||
        startswith(argv[i], &arg, "-ffp-contract=") ||
        startswith(argv[i], &arg, "-fexcess-precision=") ||
        startswith(argv[i], &arg, "-fno-builtin-") ||
        startswith(argv[i], &arg, "-fmacro-prefix-map=") ||
        startswith(argv[i], &arg, "-ffile-prefix-map=") ||
        startswith(argv[i], &arg, "-fdebug-prefix-map=") ||
        startswith(argv[i], &arg, "-ftree-") ||
        startswith(argv[i], &arg, "-fno-tree-") ||
        startswith(argv[i], &arg, "-fipa-") ||
        startswith(argv[i], &arg, "-fno-ipa-") ||
        !strcmp(argv[i], "-fdollars-in-identifiers") ||
        !strcmp(argv[i], "-ffreestanding") ||
        !strcmp(argv[i], "-ffat-lto-objects") ||
        !strcmp(argv[i], "-fno-fat-lto-objects") ||
        !strcmp(argv[i], "-fcolor-diagnostics") ||
        !strcmp(argv[i], "-fno-color-diagnostics") ||
        !strcmp(argv[i], "-fcaret-diagnostics") ||
        !strcmp(argv[i], "-fno-caret-diagnostics") ||
        !strcmp(argv[i], "-fvisibility-inlines-hidden") ||
        !strcmp(argv[i], "-fmerge-all-constants") ||
        !strcmp(argv[i], "-fno-merge-constants") ||
        !strcmp(argv[i], "-fmath-errno") ||
        !strcmp(argv[i], "-fno-math-errno") ||
        !strcmp(argv[i], "-ftrapping-math") ||
        !strcmp(argv[i], "-fno-trapping-math") ||
        !strcmp(argv[i], "-frounding-math") ||
        !strcmp(argv[i], "-fno-rounding-math") ||
        !strcmp(argv[i], "-fno-semantic-interposition") ||
        !strcmp(argv[i], "-fident") ||
        !strcmp(argv[i], "-fno-ident") ||
        !strcmp(argv[i], "-frecord-gcc-switches") ||
        !strcmp(argv[i], "-fbuiltin") ||
        !strcmp(argv[i], "-fno-builtin") ||
        !strcmp(argv[i], "-fno-fast-math") ||
        !strcmp(argv[i], "-funwind-tables") ||
        !strcmp(argv[i], "-fno-unwind-tables") ||
        !strcmp(argv[i], "-fasynchronous-unwind-tables") ||
        !strcmp(argv[i], "-fno-asynchronous-unwind-tables") ||
        !strcmp(argv[i], "-fno-delete-null-pointer-checks") ||
        !strcmp(argv[i], "-fexceptions") ||
        !strcmp(argv[i], "-fno-exceptions") ||
        !strcmp(argv[i], "-fno-stack-protector") ||
        !strcmp(argv[i], "-foptimize-sibling-calls") ||
        !strcmp(argv[i], "-fno-optimize-sibling-calls") ||
        !strcmp(argv[i], "-finline-functions") ||
        !strcmp(argv[i], "-fno-inline") ||
        !strcmp(argv[i], "-fno-inline-functions") ||
        !strcmp(argv[i], "-fpeel-loops") ||
        !strcmp(argv[i], "-fsplit-loops") ||
        !strcmp(argv[i], "-fprefetch-loop-arrays") ||
        !strcmp(argv[i], "-m64") ||
        !strcmp(argv[i], "-malign-double") ||
        !strcmp(argv[i], "-mfpmath=sse") ||
        !strcmp(argv[i], "-mno-red-zone") ||
        !strcmp(argv[i], "-w"))
      continue;

    if (!strcmp(argv[i], "-pedantic") ||
        !strcmp(argv[i], "--pedantic") ||
        !strcmp(argv[i], "-pedantic-errors") ||
        !strcmp(argv[i], "--pedantic-errors")) {
      opt_pedantic = true;
      continue;
    }

    error("unknown argument: %s", argv[i]);
  }

  if (opt_strict_iso)
    is_iso_std = true;

  if (!opt_E && opt_dM)
    error("option -dM without -E not supported");

  if (opt_MG && !opt_M)
    error("option -MG must be used with -M or -MM");

  if (!has_gnu_keywords_option)
    opt_gnu_keywords = !is_iso_std;

  if (opt_B) {
    char *as_b = format("%s/%s", opt_B, default_as);
    if (file_exists(as_b))
      default_as = as_b;
  }

  pir_init_target_info();

  if (opt_math_errno_override >= 0) {
    opt_math_errno = (opt_math_errno_override != 0);
  } else if (opt_fast_math) {
    opt_math_errno = false;
  } else {
    bool is_darwin = pir_tinfo.loaded
        ? (strcmp(pir_tinfo.os, "macos") == 0)
        : (opt_pir_target && (strstr(opt_pir_target, "darwin") || strstr(opt_pir_target, "macos")));
    opt_math_errno = !is_darwin;
  }

  if (opt_dumpmachine) {
    if (!dumpmachine_str)
      error("'-dumpmachine' not configured");
    puts(dumpmachine_str);
    exit(0);
  }

  if (opt_print_search_dirs) {
    StringArray dirs = {0};
    platform_search_dirs(&dirs);
    printf("libraries: =");
    for (int i = 0; i < dirs.len; i++)
      printf("%s%s", dirs.data[i], (i + 1 != dirs.len) ? ":" : "\n");
    if (dirs.len == 0)
      putchar('\n');
    exit(0);
  }

  if (pir_target_accepts_elf_ld_flags()) {
    for (int i = 0; i < elf_ld_flags.len; i++)
      strarray_push(&opt_ld_flags, elf_ld_flags.data[i]);
  }

  if (opt_char_signedness != 0)
    ty_pchar->is_unsigned = (opt_char_signedness > 0);
  else
    ty_pchar->is_unsigned = pir_default_char_is_unsigned();

  build_incl_paths(opt_B, opt_nostdinc, &isystem, &idirafter);

  build_ld_paths(opt_B, &libpaths);

  return input_args->len - non_input_cnt;
}

static FILE *open_file(const char *path) {
  if (!strcmp(path, "-"))
    return stdout;

  FILE *out = fopen(path, "w");
  if (!out)
    error("cannot open output file: %s: %s", path, strerror(errno));
  return out;
}

static void close_file(FILE *file) {
  if (file == stdout)
    fflush(file);
  else
    fclose(file);
}

// Replace file extension
static const char *replace_extn(const char *tmpl, const char *extn) {
  char *filename = basename(strdup(tmpl));
  char *dot = strrchr(filename, '.');
  if (dot)
    *dot = '\0';
  return format("%s%s", filename, extn);
}

void cleanup_exit(int status) {
  if (is_fork_child)
    _exit(status);

  for (int i = 0; i < tmpfiles.len; i++)
    unlink(tmpfiles.data[i]);
  if (tmp_folder)
    rmdir(tmp_folder);

  exit(status);
}

static char *create_tmpfile(void) {
  if (!tmp_folder) {
    const char *td = getenv("TMPDIR");
    if (!td || td[0] == '\0')
      td = "/tmp";
    size_t dlen = strlen(td);
    while (dlen > 1 && td[dlen - 1] == '/')
      dlen--;
    char *tmpl = (dlen == 1 && td[0] == '/')
                     ? strdup("/slimcc-XXXXXX")
                     : format("%.*s/slimcc-XXXXXX", (int)dlen, td);
    tmp_folder = mkdtemp(tmpl);
    if (!tmp_folder)
      error("mkdtemp failed: %s", strerror(errno));
  }
  static int64_t i;
  char *path = format("%s/%" PRIi64, tmp_folder, i++);

  strarray_push(&tmpfiles, path);
  return path;
}

void run_subprocess(const char **argv) {
  if (opt_verbose) {
    fprintf(stderr, "\"%s\"", argv[0]);
    for (int i = 1; argv[i]; i++)
      fprintf(stderr, " \"%s\"", argv[i]);
    fprintf(stderr, "\n");

    if (opt_verbose_noop)
      return;
  }

  extern char **environ;
  pid_t id;
  int status;
  if (posix_spawnp(&id, argv[0], NULL, NULL, (char *const *)argv, environ) ||
      waitpid(id, &status, 0) <= 0 ||
      status != 0) {
    fprintf(stderr, "exec failed: %s\n", argv[0]);
    cleanup_exit(1);
  }
}

static int fork_cc1(const char *input, const char *output) {
  pid_t id = fork();
  if (id == 0) {
    is_fork_child = true;
    cc1(input, output);
    _exit(0);
  }
  return id;
}

static void run_cc1(const char *input, const char *output) {
  if (opt_verbose_noop)
    return;

  if (nofork) {
    cc1(input, output);
    return;
  }

  int id = fork_cc1(input, output);

  int status;
  if (waitpid(id, &status, 0) <= 0)
    cleanup_exit(1);
  if (WIFSIGNALED(status)) {
    fprintf(stderr, "slimcc: internal compiler error: cc1 killed by signal %d\n", WTERMSIG(status));
    cleanup_exit(1);
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    cleanup_exit(1);
}

static void run_pirc_compile(StringArray *inputs, const char *output, bool whole_program) {
  if (!whole_program) {
    run_assembler_multi(inputs, output);
    return;
  }
  StringArray arr = {0};
  const char *pirc_bin = (opt_pirc && opt_pirc[0]) ? opt_pirc : default_as;
  strarray_push(&arr, (pirc_bin && pirc_bin[0]) ? pirc_bin : "pirc");
  if (opt_pir_target && opt_pir_target[0] && strcmp(opt_pir_target, "generic") != 0) {
    strarray_push(&arr, "--target");
    strarray_push(&arr, opt_pir_target);
  }
  if (opt_pir_caps && opt_pir_caps[0]) {
    strarray_push(&arr, "--caps");
    strarray_push(&arr, opt_pir_caps);
  }
  strarray_push(&arr, opt_pir_opt_level == 0 ? "-O0" : opt_pir_opt_level == 1 ? "-O1" : opt_pir_opt_level == 2 ? "-O2" : "-O3");
  strarray_push(&arr, "--whole-program");
  strarray_push(&arr, "-c");
  for (int i = 0; i < inputs->len; i++)
    strarray_push(&arr, inputs->data[i]);
  strarray_push(&arr, "-o");
  strarray_push(&arr, output);
  strarray_push(&arr, NULL);
  run_subprocess(arr.data);
}

static void run_cc1_as(const char *input, const char *output) {
  if (opt_verbose_noop) {
    char *tmp = create_tmpfile();
    if (opt_whole_program == 1) {
      StringArray one = {0};
      strarray_push(&one, tmp);
      run_pirc_compile(&one, output, true);
    } else {
      run_assembler(tmp, output);
    }
    return;
  }

  char *tmp = create_tmpfile();
  run_cc1(input, tmp);
  if (opt_whole_program == 1) {
    StringArray one = {0};
    strarray_push(&one, tmp);
    run_pirc_compile(&one, output, true);
  } else {
    run_assembler(tmp, output);
  }
}

static void print_linemarker(FILE *out, Token *tok) {
  const char *name = display_files.data[tok->display_file_no];
  if (!strcmp(name, "-"))
    name = "<stdin>";
  fprintf(out, "# %d \"", tok->display_line_no);
  for (const char *p = name; *p; p++) {
    if (*p == '\\' || *p == '"')
      fputc('\\', out), fputc(*p, out);
    else if (*p == '\n')
      fputs("\\n", out);
    else if (*p == '\r')
      fputs("\\r", out);
    else if (*p == '\t')
      fputs("\\t", out);
    else
      fputc(*p, out);
  }
  fputs("\"\n", out);
}

static bool needs_space_between(Token *prev, Token *cur) {
  if (!prev || cur->at_bol || cur->has_space || prev->len <= 0 || cur->len <= 0)
    return false;
  char a = prev->loc[prev->len - 1];
  char b = cur->loc[0];
  if (prev->kind == TK_PP_NUM && (b == '+' || b == '-') &&
      (a == 'e' || a == 'E' || a == 'p' || a == 'P'))
    return true;
  if ((prev->kind == TK_IDENT || prev->kind == TK_PP_NUM) &&
      (cur->kind == TK_IDENT || cur->kind == TK_PP_NUM ||
       cur->kind == TK_STR || cur->kind == TK_CHAR_LIT ||
       b == '.' || b == '"' || b == '\''))
    return true;
  if (prev->kind >= TK_PUNCT && prev->kind < TK_PUNCT_END &&
      cur->kind >= TK_PUNCT && cur->kind < TK_PUNCT_END) {
    if (a == b && (a == '+' || a == '-' || a == '&' || a == '|' || a == '<' ||
                   a == '>' || a == '=' || a == '#' || a == ':' || a == '.'))
      return true;
    if (b == '=' && (a == '!' || a == '+' || a == '-' || a == '*' || a == '/' ||
                     a == '%' || a == '^' || a == '&' || a == '|' || a == '<' || a == '>'))
      return true;
    if ((a == '-' && b == '>') || (a == '/' && (b == '*' || b == '/')) ||
        (a == '<' && (b == ':' || b == '%')) || (a == '%' && (b == '>' || b == ':')) ||
        (a == ':' && (b == '>' || b == '%')))
      return true;
  }
  if (prev->kind == TK_DOT && (cur->kind == TK_PP_NUM || b == '.'))
    return true;
  return false;
}

static void print_tokens(Token *tok, FILE *out) {
  if (opt_P) {
    tok->at_bol = false;
    Token *prev = NULL;
    bool pending_bol = false;
    for (; tok->kind != TK_EOF; tok = tok->next) {
      if (tok->kind == TK_PMARK) {
        if (tok->at_bol)
          pending_bol = true;
        continue;
      }
      if (tok->at_bol || pending_bol) {
        if (prev)
          fputc('\n', out);
        prev = NULL;
        pending_bol = false;
      }
      if (tok->has_space || needs_space_between(prev, tok))
        fputc(' ', out);
      fprintf(out, "%.*s", tok->len, tok->loc);
      prev = tok;
    }
    fputc('\n', out);
    return;
  }

  int64_t line = 0;
  int file_no = -1;
  bool after_tok = false;
  bool pending_bol = false;
  Token *prev = NULL;
  for (; tok->kind != TK_EOF; tok = tok->next) {
    if (tok->kind == TK_PMARK) {
      if (tok->at_bol && after_tok) {
        fputc('\n', out);
        line++;
        after_tok = false;
        pending_bol = true;
        prev = NULL;
      }
      continue;
    }
    if (tok->kind == TK_FMARK) {
      if (tok->display_file_no == tok->next->display_file_no && tok->next->kind != TK_EOF)
        continue;
      if (after_tok)
        fputc('\n', out);
      print_linemarker(out, tok);
      file_no = tok->display_file_no;
      line = tok->display_line_no;
      after_tok = false;
      pending_bol = false;
      prev = NULL;
      continue;
    }

    if (file_no != tok->display_file_no) {
      if (after_tok)
        fputc('\n', out);
      print_linemarker(out, tok);
      file_no = tok->display_file_no;
      line = tok->display_line_no;
      pending_bol = false;
      prev = NULL;

    } else if (tok->at_bol || pending_bol) {
      if (after_tok) {
        fputc('\n', out);
        line++;
      }
      int64_t diff = (int64_t)tok->display_line_no - line;
      if (diff) {
        if (diff > 0 && diff <= 8)
          fprintf(out, "%.*s", (int)diff, "\n\n\n\n\n\n\n\n");
        else
          print_linemarker(out, tok);

        line = tok->display_line_no;
      }
      pending_bol = false;
      prev = NULL;
    }

    if (tok->has_space || needs_space_between(prev, tok))
      fputc(' ', out);

    fprintf(out, "%.*s", tok->len, tok->loc);
    after_tok = true;
    prev = tok;
  }
  fputc('\n', out);
}

bool in_sysincl_path(int idx) {
  if (idx < include_paths.len)
    return idx >= incl_cnt;
  return (idx - include_paths.len) >= fw_user_cnt;
}

bool ignore_missing_dep(const char *path, const char *filename, Token *tok) {
  if (!path) {
    if (opt_MG) {
      add_dep_file(filename, false);
      return true;
    }
    if (tok)
      error_tok(tok, "file not found");
    error("`%s` file not found", filename);
  }
  return false;
}

void add_dep_file(const char *path, bool is_sys) {
  if (opt_M || opt_MD) {
    if (is_sys && opt_MM)
      return;

    static HashMap map;
    HashEntry *ent = hashmap_get_or_insert(&map, path, strlen(path));
    if (ent->val)
      return;
    ent->val = (void *)1;
    strarray_push(&dep_files, path);
  }
}

static const char *skip_dot_slash(const char *p) {
  if (*p == '.' && p[1] == '/') {
    for (p += 2; *p == '/';)
      p++;
  }
  return p;
}

static const char *print_dep_outpath(const char *input) {
  if (opt_MF)
    return opt_MF;
  if (opt_MD)
    return replace_extn(opt_o ? opt_o : input, ".d");
  return opt_o ? opt_o : "-";
}

static void print_dependencies(const char *input, FILE *out) {
  if (opt_MT)
    fprintf(out, "%s:", opt_MT);
  else
    fprintf(out, "%s:", quote_makefile(replace_extn(input, ".o")));

  for (int i = 0; i < dep_files.len; i++)
    fprintf(out, " \\\n  %s", skip_dot_slash(dep_files.data[i]));

  fputc('\n', out);

  if (opt_MP)
    for (int i = 1; i < dep_files.len; i++)
      fprintf(out, "%s:\n", quote_makefile(skip_dot_slash(dep_files.data[i])));
}

static void cc1(const char *input, const char *output) {
  arena_on(&cc1_arena);
  arena_on(&pp_arena);

  init_macros();
  platform_init_cc1();
  cli_macros();

  FILE *out = open_file(output);

  Token *tok = preprocess(input, &opt_include, &opt_imacros);

  if (opt_M) {
    print_dependencies(input, out);

    close_file(out);
    arena_off(&pp_arena);
    arena_off(&cc1_arena);
    return;
  }

  if (opt_MD) {
    FILE *out2 = open_file(print_dep_outpath(input));

    print_dependencies(input, out2);

    close_file(out2);
  }

  if (opt_E) {
    if (opt_dM)
      dump_defines(out);
    else
      print_tokens(tok, out);

    close_file(out);
    arena_off(&pp_arena);
    arena_off(&cc1_arena);
    return;
  }

  tok = prepare_parse(tok);

  arena_off(&pp_arena);

  Obj *prog = parse(tok);

  codegen(prog, out);

  close_file(out);
  arena_off(&cc1_arena);
}

bool file_exists(const char *path) {
  struct stat st;
  return !stat(path, &st);
}

static bool file_is_pir_text(const char *path) {
  FILE *fp = fopen(path, "rb");
  if (!fp)
    return false;
  unsigned char buf[4096];
  size_t n = fread(buf, 1, sizeof(buf), fp);
  fclose(fp);
  if (n == 0)
    return false;
  /* Binary objects (Mach-O, ELF, COFF, ar archives) contain NUL bytes or non-ASCII magic. */
  for (size_t i = 0; i < n; i++) {
    if (buf[i] == 0)
      return false;
  }
  size_t pos = 0;
  while (pos < n) {
    while (pos < n && (buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\r' || buf[pos] == '\n'))
      pos++;
    if (pos < n && buf[pos] == ';') {
      while (pos < n && buf[pos] != '\n')
        pos++;
      continue;
    }
    break;
  }
  if (pos >= n)
    return false;
  const char *p = (const char *)(buf + pos);
  size_t rem = n - pos;
  static const char *const prefixes[] = {
    ".target ", ".target\t",
    ".file ",   ".file\t",
    ".type ",   ".type\t",
    ".sig ",    ".sig\t",
    ".rodata ", ".rodata\t",
    ".data ",   ".data\t",
    ".tls ",    ".tls\t",
    ".proc ",   ".proc\t",
    ".alias ",  ".alias\t",
    ".asm ",    ".asm\t",
    ".dbg_",
    "pir ",
  };
  for (size_t k = 0; k < sizeof(prefixes) / sizeof(prefixes[0]); k++) {
    size_t plen = strlen(prefixes[k]);
    if (rem >= plen && memcmp(p, prefixes[k], plen) == 0)
      return true;
  }
  return false;
}

static FileType get_file_type(const char *filename) {
  const char *p = strrchr(filename, '.');
  if (p && p[1] && !p[2]) {
    switch (p[1]) {
    case 'c':
    case 'i': return FILE_C;
    case 's': return FILE_ASM;
    case 'S': return FILE_ASM_PP;
    case 'h':
      if (opt_E)
        return FILE_C;
      error("pch not supported");
    }
  }
  if (!strcmp(filename, "-")) {
    if (opt_E)
      return FILE_C;
    error("-E or -x required when input is from standard input");
  }
  return FILE_LDARG;
}

int main(int argc, char **argv) {
  argv0 = argv[0];
  platform_init_driver();

  StringArray input_args = {0};
  int input_cnt = parse_args(argc, argv, &input_args);

  if (opt_verbose)
    version();

  if (!input_cnt) {
    if (opt_verbose)
      exit(0);
    error("no input files");
  }

  if (input_cnt == 1 && (opt_M || opt_E || opt_S))
    nofork = true;

  StringArray ld_args = {0};
  StringArray lto_pir_inputs = {0};
  int lto_ld_insert_pos = -1;
  bool has_native_obj = false;
  FileType opt_x = FILE_NONE;
  for (int i = 0; i < input_args.len; i++) {
    const char *input = input_args.data[i];

    if (!strcmp(input, "-x")) {
      opt_x = parse_opt_x(input_args.data[++i]);
      continue;
    }

    const char *arg;
    if (startswith(input, &arg, "-Wl,") || startswith(input, &arg, "-l")) {
      if (opt_M || opt_E || opt_S || opt_c)
        continue;
      strarray_push(&ld_args, input);
      continue;
    }

    if (!strcmp(input, "-Xlinker")) {
      const char *val = input_args.data[++i];
      if (opt_M || opt_E || opt_S || opt_c)
        continue;
      strarray_push(&ld_args, "-Xlinker");
      strarray_push(&ld_args, val);
      continue;
    }

    FileType type = opt_x ? opt_x : get_file_type(input);

    if (type == FILE_ASM || type == FILE_ASM_PP) {
      if (opt_M || opt_E || opt_S)
        continue;
      if (opt_c) {
        run_host_assembler(input, (opt_o ? opt_o : replace_extn(input, ".o")),
                           type == FILE_ASM_PP, &asm_pp_args);
        continue;
      }
      char *tmp = create_tmpfile();
      run_host_assembler(input, tmp, type == FILE_ASM_PP, &asm_pp_args);
      strarray_push(&ld_args, tmp);
      has_native_obj = true;
      continue;
    }

    if (type == FILE_LDARG) {
      if (opt_M || opt_E || opt_S || opt_c) {
        if (!file_exists(input)) {
          fprintf(stderr, "linker input file '%s' not found\n", input);
          cleanup_exit(1);
        }
        continue;
      }
      if (file_is_pir_text(input)) {
        if (lto_ld_insert_pos < 0)
          lto_ld_insert_pos = ld_args.len;
        strarray_push(&lto_pir_inputs, input);
      } else {
        strarray_push(&ld_args, input);
        has_native_obj = true;
      }
      continue;
    }

    if (opt_M) {
      run_cc1(input, print_dep_outpath(input));
      continue;
    }
    if (opt_E) {
      run_cc1(input, (opt_o ? opt_o : "-"));
      continue;
    }
    if (opt_S) {
      if (opt_emit_pir) {
        run_cc1(input, (opt_o ? opt_o : replace_extn(input, ".pir")));
      } else {
        char *tmp = create_tmpfile();
        run_cc1(input, tmp);
        /* Invoke pirc -S to translate PIR -> target assembly */
        StringArray pargs = {0};
        strarray_push(&pargs, opt_pirc ? opt_pirc : default_as);
        if (opt_pir_target && opt_pir_target[0] && strcmp(opt_pir_target, "generic") != 0) {
          strarray_push(&pargs, "--target");
          strarray_push(&pargs, opt_pir_target);
        }
        if (opt_pir_caps && opt_pir_caps[0]) {
          strarray_push(&pargs, "--caps");
          strarray_push(&pargs, opt_pir_caps);
        }
        strarray_push(&pargs, opt_pir_opt_level == 0 ? "-O0" : opt_pir_opt_level == 1 ? "-O1" : opt_pir_opt_level == 2 ? "-O2" : "-O3");
        if (opt_whole_program == 1)
          strarray_push(&pargs, "--whole-program");
        strarray_push(&pargs, "-S");
        strarray_push(&pargs, tmp);
        strarray_push(&pargs, "-o");
        strarray_push(&pargs, opt_o ? opt_o : replace_extn(input, ".s"));
        strarray_push(&pargs, NULL);
        run_subprocess(pargs.data);
      }
      continue;
    }
    if (opt_emit_pir) {
      run_cc1(input, (opt_o ? opt_o : replace_extn(input, ".pir")));
      continue;
    }
    if (opt_c) {
      if (opt_flto)
        run_cc1(input, (opt_o ? opt_o : replace_extn(input, ".o")));
      else
        run_cc1_as(input, (opt_o ? opt_o : replace_extn(input, ".o")));
      continue;
    }
    if (opt_flto || opt_whole_program == 1) {
      char *tmp = create_tmpfile();
      run_cc1(input, tmp);
      if (lto_ld_insert_pos < 0)
        lto_ld_insert_pos = ld_args.len;
      strarray_push(&lto_pir_inputs, tmp);
      continue;
    }
    char *tmp = create_tmpfile();
    run_cc1_as(input, tmp);
    strarray_push(&ld_args, tmp);
    has_native_obj = true;
    continue;
  }

  if (lto_pir_inputs.len > 0) {
    bool is_final_exe = !opt_shared && !opt_relocatable && !opt_rdynamic &&
                        !opt_c && !opt_S && !opt_E && !opt_M;
    bool use_whole_program = (opt_whole_program == 1) ||
                             (opt_whole_program < 0 && is_final_exe && !has_native_obj);
    char *lto_obj = create_tmpfile();
    run_pirc_compile(&lto_pir_inputs, lto_obj, use_whole_program);
    StringArray merged_ld_args = {0};
    int ins = (lto_ld_insert_pos >= 0 && lto_ld_insert_pos <= ld_args.len) ? lto_ld_insert_pos : 0;
    for (int i = 0; i < ins; i++)
      strarray_push(&merged_ld_args, ld_args.data[i]);
    strarray_push(&merged_ld_args, lto_obj);
    for (int i = ins; i < ld_args.len; i++)
      strarray_push(&merged_ld_args, ld_args.data[i]);
    ld_args = merged_ld_args;
  }

  if (ld_args.len)
    run_linker(&ld_paths, &ld_args, opt_o ? opt_o : "a.out");

  cleanup_exit(0);
}
