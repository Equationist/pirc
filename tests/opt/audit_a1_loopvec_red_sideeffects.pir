// OPT_LEVEL: -O2
// EXPECT_RET: 0
// EXPECT_LIR_FORBIDS: load.v4i32
// Regression test: reduction loop containing trapping div_s or atomic_load must NOT be vectorized.

target "aarch64-apple-darwin"

extern func @malloc(%sz: i64) -> ptr cc "c" nounwind
extern func @free(%p: ptr) -> void cc "c" nounwind

func @sum_with_div(%arr: ptr noalias, %n: i64, %d: i32) -> i32 cc "c" noinline {
.entry:
    jmp .hdr(0, 0)

.hdr(%i: i64, %acc: i32):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, .body, .exit

.body:
    %off = shl.i64 %i, 2 [mask]
    %p = ptr_add.i64 %arr, %off
    %v = load.i32 %p, align 4
    %chk = div_s.i32 %v, %d
    %acc1 = add.i32 %acc, %v [wrap]
    %i1 = add.i64 %i, 1 [wrap]
    jmp .hdr(%i1, %acc1)

.exit:
    ret %acc
}

func @sum_with_atomic(%arr: ptr noalias, %flag: ptr, %n: i64) -> i32 cc "c" noinline {
.entry:
    jmp .hdr(0, 0)

.hdr(%i: i64, %acc: i32):
    %ok = cmp_lt_s.i64 %i, %n
    br %ok, .body, .exit

.body:
    %off = shl.i64 %i, 2 [mask]
    %p = ptr_add.i64 %arr, %off
    %v = load.i32 %p, align 4
    %al = atomic_load.i32 %flag [acquire]
    %acc1 = add.i32 %acc, %v [wrap]
    %i1 = add.i64 %i, 1 [wrap]
    jmp .hdr(%i1, %acc1)

.exit:
    ret %acc
}

export func @main() -> i32 cc "c" {
.entry:
    %buf = call @malloc(128)
    %flag = alloca i32, align 4
    store.i32 1, %flag, align 4
    jmp .init(0)

.init(%k: i64):
    %done = cmp_ge_s.i64 %k, 16
    br %done, .run, .init_b

.init_b:
    %off = shl.i64 %k, 2 [mask]
    %p = ptr_add.i64 %buf, %off
    %kv = trunc.i32 %k
    store.i32 %kv, %p, align 4
    %k1 = add.i64 %k, 1 [wrap]
    jmp .init(%k1)

.run:
    %r1 = call @sum_with_div(%buf, 16, 1)
    %r2 = call @sum_with_atomic(%buf, %flag, 16)
    call @free(%buf)
    %ok1 = cmp_eq.i32 %r1, 120
    %ok2 = cmp_eq.i32 %r2, 120
    %ok = and.i8 %ok1, %ok2
    %res = select.i32 %ok, 0, 1
    ret %res
}
