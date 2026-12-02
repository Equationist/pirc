// Regression (R2 BUG-6): dbg_value must reject undefined @symbol operands.
file 0 "t.c"
!cu = dbg_cu { producer: "p", lang: "c", dir: "/", opt: 0 }
!ti = dbg_base { name: "i32", bits: 32, enc: signed }
!tf = dbg_func_type { ret: !ti, params: [] }
!sp = dbg_func { name: "main", file: 0, line: 1, type: !tf, scope: !cu }
!vx = dbg_var { name: "x", type: !ti, file: 0, line: 1, scope: !sp }

export func @main() -> i32 !dbg !sp {
.entry:
    dbg_value !vx, @does_not_exist
    ret 0
}
