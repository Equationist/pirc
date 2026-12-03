// MODE: LIR
// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_IN_LOOP: load.i32
// Regression (B2): LICM alloca escape analysis must stay aligned with
// pir_alias_decompose so bitcast and >32-step ptr_add chains to the same
// stack alloca never yield false PIR_ALIAS_NO.

target "aarch64-apple-darwin"

func @bitcast_alias_loop(%n: i32) -> i32 noinline nounwind {
.entry:
    %a = alloca.ptr 8, align 4
    store.i32 0, %a, align 4
    %bc = bitcast.ptr %a
    jmp .loop(1, 0)

.loop(%i: i32, %acc: i32):
    %done = cmp_gt_s.i32 %i, %n
    br %done, .exit(%acc), .body

.body:
    store.i32 %i, %bc, align 4
    %v = load.i32 %a, align 4
    %acc1 = add.i32 %acc, %v [wrap]
    %i1 = add.i32 %i, 1 [wrap]
    jmp .loop(%i1, %acc1)

.exit(%res: i32):
    ret %res
}

func @bitcast_int_roundtrip_loop(%n: i32) -> i32 noinline nounwind {
.entry:
    %a = alloca.ptr 8, align 4
    store.i32 0, %a, align 4
    %ai = bitcast.i64 %a
    %bc = bitcast.ptr %ai
    jmp .loop(1, 0)

.loop(%i: i32, %acc: i32):
    %done = cmp_gt_s.i32 %i, %n
    br %done, .exit(%acc), .body

.body:
    store.i32 %i, %bc, align 4
    %v = load.i32 %a, align 4
    %acc1 = add.i32 %acc, %v [wrap]
    %i1 = add.i32 %i, 1 [wrap]
    jmp .loop(%i1, %acc1)

.exit(%res: i32):
    ret %res
}

func @deep_gep_alias_loop(%n: i32, %z: i64) -> i32 noinline nounwind {
.entry:
    %a = alloca.ptr 8, align 4
    store.i32 0, %a, align 4
    %p01 = ptr_add.i64 %a, %z
    %p02 = ptr_add.i64 %p01, %z
    %p03 = ptr_add.i64 %p02, %z
    %p04 = ptr_add.i64 %p03, %z
    %p05 = ptr_add.i64 %p04, %z
    %p06 = ptr_add.i64 %p05, %z
    %p07 = ptr_add.i64 %p06, %z
    %p08 = ptr_add.i64 %p07, %z
    %p09 = ptr_add.i64 %p08, %z
    %p10 = ptr_add.i64 %p09, %z
    %p11 = ptr_add.i64 %p10, %z
    %p12 = ptr_add.i64 %p11, %z
    %p13 = ptr_add.i64 %p12, %z
    %p14 = ptr_add.i64 %p13, %z
    %p15 = ptr_add.i64 %p14, %z
    %p16 = ptr_add.i64 %p15, %z
    %p17 = ptr_add.i64 %p16, %z
    %p18 = ptr_add.i64 %p17, %z
    %p19 = ptr_add.i64 %p18, %z
    %p20 = ptr_add.i64 %p19, %z
    %p21 = ptr_add.i64 %p20, %z
    %p22 = ptr_add.i64 %p21, %z
    %p23 = ptr_add.i64 %p22, %z
    %p24 = ptr_add.i64 %p23, %z
    %p25 = ptr_add.i64 %p24, %z
    %p26 = ptr_add.i64 %p25, %z
    %p27 = ptr_add.i64 %p26, %z
    %p28 = ptr_add.i64 %p27, %z
    %p29 = ptr_add.i64 %p28, %z
    %p30 = ptr_add.i64 %p29, %z
    %p31 = ptr_add.i64 %p30, %z
    %p32 = ptr_add.i64 %p31, %z
    %p33 = ptr_add.i64 %p32, %z
    jmp .loop(1, 0)

.loop(%i: i32, %acc: i32):
    %done = cmp_gt_s.i32 %i, %n
    br %done, .exit(%acc), .body

.body:
    store.i32 %i, %p33, align 4
    %v = load.i32 %a, align 4
    %acc1 = add.i32 %acc, %v [wrap]
    %i1 = add.i32 %i, 1 [wrap]
    jmp .loop(%i1, %acc1)

.exit(%res: i32):
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r1 = call @bitcast_alias_loop(4)
    %r2 = call @bitcast_int_roundtrip_loop(4)
    %r3 = call @deep_gep_alias_loop(4, 0)
    %ok1 = cmp_eq.i32 %r1, 10
    %ok2 = cmp_eq.i32 %r2, 10
    %ok3 = cmp_eq.i32 %r3, 10
    %a1 = and.i8 %ok1, %ok2
    %all = and.i8 %a1, %ok3
    %ret = select.i32 %all, 0, 1
    ret %ret
}
