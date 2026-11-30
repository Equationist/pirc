// EXPECT_FAIL: function !dbg attachment must reference a dbg_func record
file 0 "bad.c"
!cu  = dbg_cu { producer: "pirc", lang: "c99", dir: ".", opt: 0 }
!ti  = dbg_base { name: "i32", bits: 32, enc: signed }
!var = dbg_var { name: "x", type: !ti, file: 0, line: 1, scope: !cu }
func @f() -> void !dbg !var {
.entry:
    ret
}
