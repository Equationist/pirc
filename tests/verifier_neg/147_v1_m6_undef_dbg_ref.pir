// EXPECT_FAIL: undefined debug metadata reference
file 0 "bad.c"
!t_fn = dbg_func_type { ret: void, params: [] }
!sp   = dbg_func { name: "f", file: 0, line: 1, type: !t_fn, scope: !missing_cu }
func @f() -> void !dbg !sp {
.entry:
    ret
}
