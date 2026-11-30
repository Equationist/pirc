// OPT_LEVEL: -O2
// CHECK-NOT: alloca_ptr
// CHECK: dbg_value !v_acc
// CHECK: dbg_value !v_dead, undef
// CHECK: inlined_at !inl_loc_

file 0 "opt_dbg.c"

!cu0    = dbg_cu { producer: "pirc-opt 1.0", lang: "c99", dir: "/src", opt: 2 }
!t_i32  = dbg_base { name: "int", bits: 32, enc: signed }
!t_fn   = dbg_func_type { ret: !t_i32, params: [ !t_i32 ] }
!sp_add = dbg_func { name: "add_one", link: "add_one", file: 0, line: 2, type: !t_fn, scope: !cu0 }
!v_acc  = dbg_var { name: "acc", type: !t_i32, file: 0, line: 3, scope: !sp_add }
!v_dead = dbg_var { name: "dead", type: !t_i32, file: 0, line: 4, scope: !sp_add }
!sp_top = dbg_func { name: "top", link: "top", file: 0, line: 10, type: !t_fn, scope: !cu0 }

func @add_one(%x: i32) -> i32 inline nounwind !dbg !sp_add {
.entry:
    loc 0, 3, 5, scope !sp_add
    %slot = alloca i32, align 4
    dbg_declare !v_acc, %slot
    store.i32 %x, %slot, align 4
    %d = mul.i32 %x, 999 [wrap]
    dbg_value !v_dead, %d
    %v = load.i32 %slot, align 4
    %r = add.i32 %v, 1 [wrap]
    ret %r
}

export func @top(%n: i32) -> i32 nounwind !dbg !sp_top {
.entry:
    loc 0, 11, 5, scope !sp_top
    %r = call @add_one(%n)
    ret %r
}
