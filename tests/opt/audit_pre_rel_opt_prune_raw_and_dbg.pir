; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: .proc @raw"audit_raw_asm_helper"
; EXPECT_LIR_FORBIDS: .proc extern @raw"audit_raw_asm_helper"
; Regression (pre-release B1): pir_opt_prune_dead_internal_funcs (invoked during
; -S/-c at -O2) must strip PIR_RAW_SYM_PREFIX when matching .asm/naked_asm
; references, and clear fn->dbg_id when converting dead internal defs with !dbg
; to extern (verified under PIR_VERIFY_ALL=1).
.target "aarch64-apple-darwin"

.file 0, "prune_dbg.c"
.dbg_cu !cu0, producer="pirc 1.0", lang="c99", dir="/src", opt=2
.dbg_base !t_i32, name="int", bits=32, enc=signed
.dbg_proc_type !t_fn, ret=!t_i32, params=()
.dbg_proc !sp_dead, name="dead_dbg_helper", link="dead_dbg_helper", file=0, line=2, type=!t_fn, scope=!cu0

.asm "; ref audit_raw_asm_helper"

.proc @raw"audit_raw_asm_helper" () : i32, nounwind, noinline
entry:
    ret 9
.endproc

.proc @dead_dbg_helper () : i32, nounwind, noinline, !dbg !sp_dead
entry:
    .loc 0, 3, 5, scope !sp_dead
    ret 11
.endproc

.proc export @entry_fn () : i32, cc "c", nounwind
entry:
    ret 0
.endproc
