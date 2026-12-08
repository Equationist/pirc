// OPT_LEVEL: -O2
// EXPECT_LIR_FORBIDS: load.v2f64
// EXPECT_LIR_CONTAINS: call @strlen
// EXPECT_RET: 0
// Regression test:
// 1) loop_vec narrow i32 row_off must reject PIR_OPER_UNDEF (undef may materialize
//    differently between the wraparound guard and vector body).
// 2) gvn_resolve_rodata_ptr must not trigger signed overflow UB on extreme offsets.
// 3) gvn strlen folding must reject mismatched/narrow return types (e.g., i8).

target "aarch64-apple-darwin"

extern func @strlen(%s: ptr) -> i8 cc "c"

@short_str = data align 1 { "hello\x00" }
@arr_dst = global [32 x i8] = zeroinit, align 8
@arr_src = global [32 x i8] = zeroinit, align 8

// Must NOT vectorize when row offset is undef!
func @row_undef_no_vec(%dst: ptr, %src: ptr, %n: i32) -> void cc "c" noinline {
.entry:
    jmp .hdr(0)
.hdr(%i: i32):
    %c = cmp_lt_s.i32 %i, %n
    br %c, .body, .exit
.body:
    %idx  = add.i32 undef, %i [wrap]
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

// Extreme rodata offset + ptr_add must not trigger signed overflow UB in GVN,
// and narrow i8 @strlen declaration must NOT be folded.
func @check_rodata_and_narrow_strlen(%cond: i8) -> i8 cc "c" noinline {
.entry:
    br %cond, .call_it, .skip
.call_it:
    %p = addr @short_str
    %p1 = ptr_add.i64 %p, 4611686018427387904
    %p2 = ptr_add.i64 %p1, 4611686018427387904
    %n = call @strlen(%p2)
    ret %n
.skip:
    ret 0
}

export func @main() -> i32 cc "c" {
.entry:
    %r = call @check_rodata_and_narrow_strlen(0)
    %ok = cmp_eq.i8 %r, 0
    %ret = select.i32 %ok, 0, 1
    ret %ret
}
