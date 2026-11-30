// Roundtrip test for PIR v1.0 V1-M6: all 14 structured dbg_* records,
// !dbg attachments, scoped/inlined loc, and dbg_declare/dbg_value expressions.

file 0 "demo.rs"

!cu0    = dbg_cu { producer: "pirc-v1 1.0", lang: "rust", dir: "/src", opt: 2 }
!ns0    = dbg_namespace { name: "math", parent: !cu0, file: 0, line: 1 }
!t_i32  = dbg_base { name: "i32", bits: 32, enc: signed }
!t_u8   = dbg_base { name: "u8", bits: 8, enc: unsigned }
!t_f64  = dbg_base { name: "f64", bits: 64, enc: float }
!t_bool = dbg_base { name: "bool", bits: 8, enc: bool }
!t_ptr  = dbg_derived { kind: ptr, base: !t_i32, bits: 64 }
!t_vptr = dbg_derived { kind: ptr, base: void, bits: 64 }
!t_ci32 = dbg_derived { kind: const, base: !t_i32 }
!t_td   = dbg_derived { kind: typedef, base: !t_i32, name: "MyInt" }
!t_arr  = dbg_array { elem: !t_i32, len: 10, lower: 1 }
!t_rng  = dbg_subrange { name: "Pct", base: !t_i32, lo: 0, hi: 100 }
!t_st   = dbg_composite { kind: struct, name: "Point", bytes: 8, align: 4, file: 0, line: 5, members: [ { name: "x", type: !t_i32, offset: 0 }, { name: "flags", type: !t_u8, offset: 4, bit_offset: 0, bit_size: 3 } ] }
!t_en   = dbg_enum { name: "Color", base: !t_u8, bytes: 1, file: 0, line: 10, variants: [ { name: "Red", value: 0 }, { name: "Green", value: 1 } ] }
!t_tu   = dbg_enum { name: "OptionI32", base: !t_u8, bytes: 8, file: 0, line: 12, variants: [ { name: "None", disc: 0, type: !t_u8, offset: 0 }, { name: "Some", disc: 1, type: !t_i32, offset: 4 } ] }
!t_fn   = dbg_func_type { ret: !t_i32, params: [ !t_i32, !t_ptr ] }
!t_vfn  = dbg_func_type { ret: void, params: [] }
!gv_cnt = dbg_global { name: "counter", type: !t_i32, file: 0, line: 15, scope: !ns0 }
!sp_f   = dbg_func { name: "inc", link: "inc", file: 0, line: 20, type: !t_fn, scope: !ns0 }
!blk_f  = dbg_scope { parent: !sp_f, file: 0, line: 21, col: 4 }
!loc_c  = dbg_loc { file: 0, line: 22, col: 8, scope: !blk_f }
!v_x    = dbg_var { name: "x", type: !t_i32, file: 0, line: 20, scope: !sp_f, arg: 1 }
!v_p    = dbg_var { name: "p", type: !t_ptr, file: 0, line: 20, scope: !sp_f, arg: 2 }
!v_loc  = dbg_var { name: "tmp", type: !t_td, file: 0, line: 21, scope: !blk_f }

export @counter = global i32 = 42, align 4 !dbg !gv_cnt

export func @inc(%x: i32, %p: ptr) -> i32 cc "c" nounwind !dbg !sp_f {
.entry:
    loc 0, 20, 1, scope !sp_f
    dbg_value !v_x, %x
    dbg_value !v_p, %p, deref, plus_const 4
    %slot = alloca i32, align 4
    loc 0, 21, 5, scope !blk_f
    dbg_declare !v_loc, %slot
    store.i32 %x, %slot, align 4
    loc 0, 22, 9, scope !blk_f, inlined_at !loc_c
    %v = load.i32 %slot, align 4
    dbg_value !v_loc, %v, piece 0, 32
    %r = add.i32 %v, 1 [wrap]
    ret %r
}
