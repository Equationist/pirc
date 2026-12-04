// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_LIR_CONTAINS: load.v8i16
// Regression test: C-promoted narrow i16 bitwise xor/or/and reductions must NOT attach [wrap]
// to vector bitwise ops and must compute the exact result.

target "aarch64-apple-darwin"

extern func @malloc(%sz: i64) -> ptr cc "c" nounwind
extern func @free(%p: ptr) -> void cc "c" nounwind

func @xor_i16(%arr: ptr noalias, %n: i64) -> i16 cc "c" noinline {
.entry:
    jmp .hdr(0, 0)

.hdr(%i: i64, %acc: i16):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, .body, .exit

.body:
    %off = shl.i64 %i, 1 [mask]
    %p = ptr_add.i64 %arr, %off
    %v = load.i16 %p, align 2
    %ea = zext.i32 %acc
    %ev = zext.i32 %v
    %w = xor.i32 %ea, %ev
    %acc1 = trunc.i16 %w
    %i1 = add.i64 %i, 1 [wrap]
    jmp .hdr(%i1, %acc1)

.exit:
    ret %acc
}

func @and_i16(%arr: ptr noalias, %n: i64) -> i16 cc "c" noinline {
.entry:
    jmp .hdr(0, -1)

.hdr(%i: i64, %acc: i16):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, .body, .exit

.body:
    %off = shl.i64 %i, 1 [mask]
    %p = ptr_add.i64 %arr, %off
    %v = load.i16 %p, align 2
    %ea = zext.i32 %acc
    %ev = zext.i32 %v
    %w = and.i32 %ea, %ev
    %acc1 = trunc.i16 %w
    %i1 = add.i64 %i, 1 [wrap]
    jmp .hdr(%i1, %acc1)

.exit:
    ret %acc
}

export func @main() -> i32 cc "c" {
.entry:
    %buf = call @malloc(64)
    jmp .init(0)

.init(%k: i64):
    %done = cmp_ge_s.i64 %k, 21
    br %done, .run, .init_b

.init_b:
    %off = shl.i64 %k, 1 [mask]
    %p = ptr_add.i64 %buf, %off
    %kv0 = trunc.i16 %k
    %kv = or.i16 %kv0, 256
    store.i16 %kv, %p, align 2
    %k1 = add.i64 %k, 1 [wrap]
    jmp .init(%k1)

.run:
    // xor of (256|k) for k=0..20: 21 copies of 256 -> 256; xor(0..20)=20 => 276
    // and of (256|k) for k=0..20: 256
    %rx = call @xor_i16(%buf, 21)
    %ra = call @and_i16(%buf, 21)
    call @free(%buf)
    %ok1 = cmp_eq.i16 %rx, 276
    %ok2 = cmp_eq.i16 %ra, 256
    %ok = and.i8 %ok1, %ok2
    %res = select.i32 %ok, 0, 1
    ret %res
}
