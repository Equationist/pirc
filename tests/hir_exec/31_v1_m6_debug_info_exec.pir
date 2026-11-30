// EXPECT: 0
// End-to-end execution test with full PIR v1.0 structured debug info (V1-M6).

file 0 "v1_m6_exec.c"

!cu0    = dbg_cu { producer: "pirc-test 1.0", lang: "c99", dir: "/tmp", opt: 2 }
!ns0    = dbg_namespace { name: "demo", parent: !cu0, file: 0, line: 1 }
!t_i32  = dbg_base { name: "int", bits: 32, enc: signed }
!t_ptr  = dbg_derived { kind: ptr, base: !t_i32, bits: 64 }
!t_pair = dbg_composite { kind: struct, name: "Pair", bytes: 8, align: 4, file: 0, line: 3, members: [ { name: "a", type: !t_i32, offset: 0 }, { name: "b", type: !t_i32, offset: 4 } ] }
!t_en   = dbg_enum { name: "Kind", base: !t_i32, bytes: 4, file: 0, line: 6, variants: [ { name: "K_A", value: 1 }, { name: "K_B", value: 2 } ] }
!t_fn1  = dbg_func_type { ret: !t_i32, params: [ !t_i32 ] }
!t_fn0  = dbg_func_type { ret: !t_i32, params: [] }
!gv_g   = dbg_global { name: "g_val", type: !t_i32, file: 0, line: 9, scope: !cu0 }
!sp_hlp = dbg_func { name: "helper", link: "helper", file: 0, line: 12, type: !t_fn1, scope: !ns0 }
!v_arg  = dbg_var { name: "n", type: !t_i32, file: 0, line: 12, scope: !sp_hlp, arg: 1 }
!v_acc  = dbg_var { name: "acc", type: !t_i32, file: 0, line: 13, scope: !sp_hlp }
!v_dead = dbg_var { name: "unused", type: !t_i32, file: 0, line: 14, scope: !sp_hlp }
!sp_m   = dbg_func { name: "main", link: "main", file: 0, line: 22, type: !t_fn0, scope: !cu0 }
!blk_m  = dbg_scope { parent: !sp_m, file: 0, line: 23, col: 4 }
!v_res  = dbg_var { name: "res", type: !t_i32, file: 0, line: 23, scope: !blk_m }

@g_val = global i32 = 10, align 4 !dbg !gv_g

func @helper(%n: i32) -> i32 inline nounwind !dbg !sp_hlp {
.entry:
    loc 0, 12, 1, scope !sp_hlp
    dbg_value !v_arg, %n
    %slot = alloca i32, align 4
    dbg_declare !v_acc, %slot
    store.i32 %n, %slot, align 4
    loc 0, 14, 5, scope !sp_hlp
    %dead = mul.i32 %n, 777 [wrap]
    dbg_value !v_dead, %dead
    %v = load.i32 %slot, align 4
    %r = add.i32 %v, 32 [wrap]
    store.i32 %r, %slot, align 4
    %out = load.i32 %slot, align 4
    ret %out
}

export func @main() -> i32 !dbg !sp_m {
.entry:
    loc 0, 23, 5, scope !blk_m
    %gp = addr @g_val
    %gv = load.i32 %gp, align 4
    %r  = call @helper(%gv)
    dbg_value !v_res, %r
    loc 0, 25, 5, scope !blk_m
    %ok = cmp_eq.i32 %r, 42
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
