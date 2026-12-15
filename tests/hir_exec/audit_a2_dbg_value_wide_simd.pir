; MODE: HIR
; EXPECT_RET: 0
; Regression for Audit A2: dbg_value referencing oversized vectors (v256) and
; wide integers (i128) must lower cleanly to LIR without aborting or leaving stale types.
.target "aarch64-apple-darwin"
.file 0, "audit_a2_dbg.c"

.dbg_cu !cu0, producer="pirc-test 1.0", lang="c99", dir="/tmp", opt=0
.dbg_base !t_i32, name="int", bits=32, enc=signed
.dbg_proc_type !t_fn0, ret=!t_i32, params=()
.dbg_proc !sp_m, name="main", link="main", file=0, line=1, type=!t_fn0, scope=!cu0
.dbg_var !v_vec, name="v", type=!t_i32, file=0, line=2, scope=!sp_m
.dbg_var !v_w128, name="w", type=!t_i32, file=0, line=3, scope=!sp_m

.proc export @main () : i32, cc "c", nounwind, !dbg !sp_m
entry:
    .loc 0, 2, 1, scope !sp_m
    %v0 = splat.v8f32 2.5
    %v1 = insert.v8f32 %v0, 7.5, 5
    .dbg_value !v_vec, %v1
    %f5 = extract.v8f32 %v1, 5
    %okv = fcmp_oeq.f32 %f5, 7.5
    .loc 0, 3, 1, scope !sp_m
    %a = const.i128 100
    %b = const.i128 23
    %s = add.i128 %a, %b
    .dbg_value !v_w128, %s
    %sl = trunc.i32 %s
    %oki = cmp_eq.i32 %sl, 123
    %ok = and.i8 %okv, %oki
    %r = select.i32 %ok, 0, 1
    ret %r
.endproc
