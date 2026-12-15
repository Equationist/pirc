; MODE: HIR
; extern globals cannot attach !dbg metadata.
.target "x86_64-unknown-linux-gnu"

.file 0, "t.c"
.dbg_cu !cu0, producer="pirc", lang="c", dir="/src", opt=0
.dbg_base !t_i32, name="i32", bits=32, enc=signed
.dbg_global !gv0, name="g", type=!t_i32, file=0, line=1, scope=!cu0

.data extern @g, i32, !dbg !gv0
