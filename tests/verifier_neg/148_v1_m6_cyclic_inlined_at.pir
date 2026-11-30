// EXPECT_FAIL: cyclic inlined_at chain
file 0 "bad.c"
!cu = dbg_cu { producer: "pirc", lang: "c99", dir: ".", opt: 0 }
!l1 = dbg_loc { file: 0, line: 1, col: 1, scope: !cu, inlined_at: !l2 }
!l2 = dbg_loc { file: 0, line: 2, col: 1, scope: !cu, inlined_at: !l1 }
func @f() -> void {
.entry:
    ret
}
