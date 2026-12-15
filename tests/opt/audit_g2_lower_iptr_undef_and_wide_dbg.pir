; OPT_LEVEL: -O2
; EXPECT_RET: 0
; Regression:
; 1. pir_lower_iptr must fold identity zext/sext/trunc of undef.iptr to const.
; 2. wide_int.c legalize_wide_func must use ctx.fn (not stale fn) on dbg_value
;    after div/rem i128 reallocates mod->funcs.
; 3. aggregates.c flatten_on_scalar must not double-round f16 literals via f32.

.target "x86_64-unknown-linux-gnu"
.file 0, "t.c"

.type @S16, struct
    .field f16
.endtype

.dbg_cu !cu, producer="pirc", lang="c99", dir="/src", opt=2
.dbg_base !t128, name="i128", bits=128, enc=signed
.dbg_proc_type !ft, ret=!t128, params=(!t128, !t128)
.dbg_proc !df, name="wide_div_dbg", link="wide_div_dbg", file=0, line=1, type=!ft, scope=!cu
.dbg_var !dv, name="q", type=!t128, file=0, line=2, scope=!df

.rodata export @g_agg, @S16
    .f16 1.0004882812500002
.enddata
.rodata export @g_scalar, f16
    .f16 1.0004882812500002
.enddata

.proc @iptr_undef () : i64, noinline
entry:
    %x = zext.i64 undef.iptr
    %z = and.i64 %x, 0
    ret %z
.endproc

.proc @wide_div_dbg (%a: i128, %b: i128) : i128, noinline, !dbg !df
entry:
    %q = div_s.i128 %a, %b
    .dbg_value !dv, %q
    ret %q
.endproc

.proc export @main () : i32, cc "c"
entry:
    %u = call @iptr_undef()
    %q = call @wide_div_dbg(42, 7)
    %q32 = trunc.i32 %q
    %ok1 = cmp_eq.i32 %q32, 6
    %pa = addr @g_agg
    %ps = addr @g_scalar
    %ba = load.i16 %pa, align 2
    %bs = load.i16 %ps, align 2
    %ok2 = cmp_eq.i16 %ba, %bs
    %ok3 = cmp_eq.i16 %ba, 15361
    %ok12 = and.i8 %ok1, %ok2
    %ok = and.i8 %ok12, %ok3
    %u32 = trunc.i32 %u
    %ret = select.i32 %ok, %u32, 1
    ret %ret
.endproc
