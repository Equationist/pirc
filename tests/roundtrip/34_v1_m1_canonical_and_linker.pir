// V1-M1: Canonical grammar, literals, interleaved decls, extern+def merge,
// typed braced data, rel32, hidden, alias, @raw"...", call/invoke : @Sig,
// fn attrs (cold/inline/noinline/returns_twice/naked), and module-level asm.

target "x86_64-unknown-linux-gnu"

asm ".section .note.pir_v1_m1, \"\", @note\n.text"

// Forward extern declarations that match later definitions
extern func @helper(%x: i32) -> i32 cc "internal" nounwind
extern @g_val = global i32

// Interleaved type, sig, global, func, alias, asm
sig @HelperSig = (i32) -> i32 cc "internal"
sig @RawSig = (i64) -> i64 cc "c"

hidden @g_hidden = global i32 = 123, align 4

@g_val = global i32 = 42, align 4

// Matching extern AFTER definition
extern @g_val = global i32

@typed_table = data align 8 {
    i8 1,
    i16 -2,
    i32 300,
    i64 4000000000,
    f32 1.5,
    f32:0x7fc00042,
    f64 -2.25,
    f64:0x7ff8000000001234,
    null,
    ptr @g_val,
    rel32 @g_hidden - @typed_table,
    rel32 @g_val + 4 - @typed_table
}

@g_val_alias = alias @g_val
hidden @helper_alias = alias @helper

extern func @raw"custom.raw.sym"(%x: i64) -> i64 cc "c" nounwind

func @helper(%x: i32) -> i32 cc "internal" nounwind noinline {
.entry:
    %r = add.i32 %x, 1
    ret %r
}

// Matching extern AFTER definition
extern func @helper(%x: i32) -> i32 cc "internal" nounwind

hidden func @fast_add(%a: i32, %b: i32) -> i32 cc "internal" inline nounwind {
.entry:
    %s = add.i32 %a, %b
    ret %s
}

func @slow_path() -> void cc "internal" cold noreturn {
.entry:
    trap
}

extern func @my_setjmp(%jb: ptr) -> i32 cc "c" returns_twice

export func @naked_nop() -> void cc "c" naked {
    asm "ret"
}

export func @test_all(%p: ptr) -> i32 cc "c" {
.entry:
    %is_null = cmp_eq.ptr %p, null
    %nf32 = const.f32 f32:0x7fc00042
    %nf64 = const.f64 f64:0x7ff8000000001234
    %z32 = bitcast.i32 %nf32
    %z64 = bitcast.i64 %nf64
    %a = call @helper : @HelperSig(10)
    %b = call @helper_alias(20)
    %c = call @fast_add(%a, %b)
    invoke @helper : @HelperSig(%c) then .ok(ret) unwind .ex(exn)

.ok(%rv: i32):
    %tptr = addr @typed_table
    %aptr = addr @g_val_alias
    %gv = load.i32 %aptr, align 4
    %raw = call @raw"custom.raw.sym" : @RawSig(%z64)
    %r32 = trunc.i32 %raw
    %s1 = add.i32 %rv, %gv
    %s2 = add.i32 %s1, %z32
    %s3 = add.i32 %s2, %r32
    %nc = zext.i32 %is_null
    %out = add.i32 %s3, %nc
    br %is_null, .ret_blk(%out), .ret_blk(%out)

.ret_blk(%fin: i32):
    ret %fin

.ex(%e: ptr):
    resume %e
}
