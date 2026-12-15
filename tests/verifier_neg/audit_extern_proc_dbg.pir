; MODE: HIR
; extern procedures cannot attach !dbg metadata.
.target "x86_64-unknown-linux-gnu"

.file 0, "t.c"
.dbg_cu !cu0, producer="pirc", lang="c", dir="/src", opt=0
.dbg_proc_type !t_vfn, ret=void, params=()
.dbg_proc !sp0, name="f", link="f", file=0, line=1, type=!t_vfn, scope=!cu0

.proc extern @f () : void, cc "c", !dbg !sp0
