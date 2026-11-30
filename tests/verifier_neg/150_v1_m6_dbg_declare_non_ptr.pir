// EXPECT_FAIL: dbg_declare operand must have ptr type
file 0 "bad.c"
!cu  = dbg_cu { producer: "pirc", lang: "c99", dir: ".", opt: 0 }
!ti  = dbg_base { name: "i32", bits: 32, enc: signed }
!var = dbg_var { name: "x", type: !ti, file: 0, line: 1, scope: !cu }
func @f(%x: i32) -> void {
.entry:
    dbg_declare !var, %x
    ret
}
