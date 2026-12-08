// OPT_LEVEL: -O2
// EXPECT_LIR_FORBIDS: call @memcpy
// EXPECT_LIR_FORBIDS: alloca.ptr
// EXPECT_LIR_CONTAINS: load.v2f64
// EXPECT_LIR_CONTAINS: store.v2f64
// EXPECT_RET: 0

target "aarch64-apple-darwin"

extern func @memcpy(%dst: ptr, %src: ptr, %n: i64) -> ptr cc "c"
extern func @memmove(%dst: ptr, %src: ptr, %n: i64) -> ptr cc "c"

@arr_x = global [32 x i8] = zeroinit, align 8
@arr_y = global [32 x i8] = zeroinit, align 8

// Test 1: f64 struct copied via memcpy/memmove is fully SROA'd + bitcast-folded into pure f64 SSA.
func @vec2_copy_sum(%a: f64, %b: f64) -> f64 cc "c" noinline {
.entry:
    %s1 = alloca.ptr 16, align 8
    %s2 = alloca.ptr 16, align 8
    store.f64 %a, %s1, align 8
    %s1_8 = ptr_add.i64 %s1, 8
    store.f64 %b, %s1_8, align 8
    call @memcpy(%s2, %s1, 16) [nounwind]
    %x = load.f64 %s2, align 8
    %s2_8 = ptr_add.i64 %s2, 8
    %y = load.f64 %s2_8, align 8
    %sum = fadd.f64 %x, %y
    ret %sum
}

// Test 2: 2D/3D i32 narrow row-offset f64 stencil vectorizes to v2f64 with wraparound guard.
func @row_add_f64(%dst: ptr, %src: ptr, %row: i32, %n: i32) -> void cc "c" noinline {
.entry:
    jmp .hdr(0)
.hdr(%i: i32):
    %c = cmp_lt_s.i32 %i, %n
    br %c, .body, .exit
.body:
    %idx  = add.i32 %row, %i [wrap]
    %idx6 = sext.i64 %idx
    %off  = shl.i64 %idx6, 3 [mask]
    %ps   = ptr_add.i64 %src, %off
    %pd   = ptr_add.i64 %dst, %off
    %v    = load.f64 %ps, align 8
    %v2   = fadd.f64 %v, %v
    store.f64 %v2, %pd, align 8
    %ni   = add.i32 %i, 1 [wrap]
    jmp .hdr(%ni)
.exit:
    ret
}

export func @main() -> i32 cc "c" {
.entry:
    %r1 = call @vec2_copy_sum(1.5, 2.5)
    %ok1 = fcmp_oeq.f64 %r1, 4.0
    br %ok1, .t2, .fail
.t2:
    %px = addr @arr_x
    %py = addr @arr_y
    store.f64 3.0, %px, align 8
    %px8 = ptr_add.i64 %px, 8
    store.f64 5.0, %px8, align 8
    %px16 = ptr_add.i64 %px, 16
    store.f64 7.0, %px16, align 8
    %px24 = ptr_add.i64 %px, 24
    store.f64 9.0, %px24, align 8
    call @row_add_f64(%py, %px, 0, 4)
    %y0 = load.f64 %py, align 8
    %py24 = ptr_add.i64 %py, 24
    %y3 = load.f64 %py24, align 8
    %ys = fadd.f64 %y0, %y3
    %ok2 = fcmp_oeq.f64 %ys, 24.0
    br %ok2, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
