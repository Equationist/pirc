// OPT_LEVEL: -O2
// EXPECT_RET: 42
// EXPECT_LIR_CONTAINS: !inl_loc_5
// EXPECT_LIR_CONTAINS: !inl_loc_6
// Regression (R3 Bug 3): pir_opt_inline must probe existing mod->dbg_recs so
// synthesized !inl_loc_<N> metadata names never collide with user records.

file 0 "t.c"
!cu0       = dbg_cu { producer: "pirc", lang: "c99", dir: "/tmp", opt: 2 }
!t_i32     = dbg_base { name: "int", bits: 32, enc: signed }
!t_fn0     = dbg_func_type { ret: !t_i32, params: [] }
!sp_m      = dbg_func { name: "main", link: "main", file: 0, line: 10, type: !t_fn0, scope: !cu0 }
!inl_loc_5 = dbg_loc { file: 0, line: 1, col: 1, scope: !sp_m }

func @helper(%x: i32) -> i32 inline {
.entry:
    loc 0, 2, 1
    %r = add.i32 %x, 1 [wrap]
    ret %r
}

export func @main() -> i32 !dbg !sp_m {
.entry:
    loc 0, 11, 5, scope !sp_m
    %v = call @helper(41)
    ret %v
}
