// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_HOIST_BEFORE: .loop load.i32
// Regression test: dbg_declare/dbg_value on a non-escaping alloca must NOT mark it escaped in LICM.

target "aarch64-apple-darwin"

file 0 "licm_dbg.c"
!cu0   = dbg_cu { producer: "pirc", lang: "c99", dir: "/src", opt: 2 }
!t_i32 = dbg_base { name: "int", bits: 32, enc: signed }
!t_fn  = dbg_func_type { ret: !t_i32, params: [ !t_i32 ] }
!sp0   = dbg_func { name: "hoist_dbg", link: "hoist_dbg", file: 0, line: 1, type: !t_fn, scope: !cu0 }
!v_buf = dbg_var { name: "buf", type: !t_i32, file: 0, line: 2, scope: !sp0 }

func @hoist_dbg(%dst: ptr, %n: i64, %k: i64) -> i32 cc "c" noinline !dbg !sp0 {
.entry:
    loc 0, 2, 5, scope !sp0
    %slot = alloca.ptr 16, align 4
    dbg_declare !v_buf, %slot
    store.i32 42, %slot, align 4
    %p4 = ptr_add.i64 %slot, 4
    store.i32 99, %p4, align 4
    %idx = shl.i64 %k, 2 [mask]
    %p = ptr_add.i64 %slot, %idx
    jmp .loop(0, 0)

.loop(%i: i64, %acc: i32):
    %v = load.i32 %p, align 4
    store.i32 %v, %dst, align 4
    %acc1 = add.i32 %acc, %v [wrap]
    %i1 = add.i64 %i, 1 [wrap]
    %c = cmp_lt_s.i64 %i1, %n
    br %c, .loop(%i1, %acc1), .exit(%acc1)

.exit(%res: i32):
    ret %res
}

export func @main() -> i32 cc "c" {
.entry:
    %out = alloca i32, align 4
    store.i32 0, %out, align 4
    %r = call @hoist_dbg(%out, 4, 1)
    %ok = cmp_eq.i32 %r, 396
    %retv = select.i32 %ok, 0, 1
    ret %retv
}
