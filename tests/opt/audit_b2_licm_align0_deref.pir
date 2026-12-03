// MODE: LIR
// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_IN_LOOP: load.i32
// Regression (B2): licm_ptr_is_deref_safe must enforce required alignment
// (including natural type alignment when align == 0) against global/alloca
// alignment and constant offset before speculatively hoisting conditional loads.

target "aarch64-apple-darwin"

@g_align1 = global [16 x i8] = zeroinit, align 1
@g_align4 = global [16 x i8] = zeroinit, align 4

func @unaligned_global_loop(%n: i32, %do_load: i8) -> i32 noinline nounwind {
.entry:
    jmp .loop(0, 0)

.loop(%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit(%acc), .body

.body:
    br %do_load, .load_blk, .skip_blk

.load_blk:
    // Required alignment is 4, but @g_align1 is only align 1 -> MUST NOT speculatively hoist!
    %v = load.i32 @g_align1, align 4
    %a1 = add.i32 %acc, %v [wrap]
    jmp .latch(%a1)

.skip_blk:
    jmp .latch(%acc)

.latch(%an: i32):
    %i1 = add.i32 %i, 1 [wrap]
    jmp .loop(%i1, %an)

.exit(%res: i32):
    ret %res
}

func @unaligned_offset_loop(%n: i32, %do_load: i8) -> i32 noinline nounwind {
.entry:
    %p = ptr_add.i64 @g_align4, 1
    jmp .loop(0, 0)

.loop(%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit(%acc), .body

.body:
    br %do_load, .load_blk, .skip_blk

.load_blk:
    // Offset 1 is not 4-byte aligned -> MUST NOT speculatively hoist!
    %v = load.i32 %p, align 4
    %a1 = add.i32 %acc, %v [wrap]
    jmp .latch(%a1)

.skip_blk:
    jmp .latch(%acc)

.latch(%an: i32):
    %i1 = add.i32 %i, 1 [wrap]
    jmp .loop(%i1, %an)

.exit(%res: i32):
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // %do_load = 0: unaligned loads must NEVER execute!
    %r1 = call @unaligned_global_loop(4, 0)
    %r2 = call @unaligned_offset_loop(4, 0)
    %s = add.i32 %r1, %r2 [wrap]
    ret %s
}
