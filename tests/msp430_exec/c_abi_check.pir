target "msp430-unknown-elf"

type @S2 = { i8, i8 }
type @S6 = { i16, i16, i16 }

extern func @c_sum5(%a: i16, %b: i16, %c: i16, %d: i16, %e: i16) -> i16 cc "c" nounwind
extern func @c_make_s6(%out: retbuf(@S6), %x: i16, %y: i16, %z: i16) -> void cc "c" nounwind
extern func @c_take_s6(%k: i16, %s: byval(@S6)) -> i16 cc "c" nounwind
extern func @c_sum_va(%tag: i16, ...) -> i16 cc "c" nounwind

export func @pir_sum5(%a: i16, %b: i16, %c: i16, %d: i16, %e: i16) -> i16 cc "c" nounwind {
.entry:
    %s0 = add.i16 %a, %b [wrap]
    %s1 = add.i16 %s0, %c [wrap]
    %s2 = add.i16 %s1, %d [wrap]
    %s3 = add.i16 %s2, %e [wrap]
    ret %s3
}

export func @pir_i32_split(%a: i16, %b: i32, %c: i32) -> i32 cc "c" nounwind {
.entry:
    %a32 = sext.i32 %a
    %s0 = add.i32 %a32, %b [wrap]
    %s1 = add.i32 %s0, %c [wrap]
    ret %s1
}

export func @pir_make_s2(%out: retbuf(@S2), %a: i8, %b: i8) -> void cc "c" nounwind {
.entry:
    %p0 = field_ptr @S2, %out, 0
    %p1 = field_ptr @S2, %out, 1
    store.i8 %a, %p0, align 1
    store.i8 %b, %p1, align 1
    ret
}

export func @pir_make_s6(%out: retbuf(@S6), %x: i16, %y: i16, %z: i16) -> void cc "c" nounwind {
.entry:
    %p0 = field_ptr @S6, %out, 0
    %p1 = field_ptr @S6, %out, 1
    %p2 = field_ptr @S6, %out, 2
    store.i16 %x, %p0, align 2
    store.i16 %y, %p1, align 2
    store.i16 %z, %p2, align 2
    ret
}

export func @pir_take_s6(%k: i16, %s: byval(@S6)) -> i16 cc "c" nounwind {
.entry:
    %p0 = field_ptr @S6, %s, 0
    %p1 = field_ptr @S6, %s, 1
    %p2 = field_ptr @S6, %s, 2
    %x = load.i16 %p0, align 2
    %y = load.i16 %p1, align 2
    %z = load.i16 %p2, align 2
    %s0 = add.i16 %k, %x [wrap]
    %s1 = add.i16 %s0, %y [wrap]
    %s2 = add.i16 %s1, %z [wrap]
    ret %s2
}

export func @pir_fshr_cs(%a: i16, %b: i16, %c: i16, %d: i16, %e: i16, %f: i16, %g: i16, %h: i16, %i: i16, %j: i16) -> i16 cc "c" nounwind noinline {
.entry:
    %sh1 = shr.i16 %i, 3
    %sh2 = shl.i16 %j, 13
    %r   = or.i16 %sh1, %sh2
    %s0  = add.i16 %a, %b [wrap]
    %s1  = add.i16 %s0, %c [wrap]
    %s2  = add.i16 %s1, %d [wrap]
    %s3  = add.i16 %s2, %e [wrap]
    %s4  = add.i16 %s3, %f [wrap]
    %s5  = add.i16 %s4, %g [wrap]
    %s6  = add.i16 %s5, %h [wrap]
    %s7  = add.i16 %s6, %i [wrap]
    %s8  = add.i16 %s7, %j [wrap]
    %s9  = add.i16 %s8, %r [wrap]
    ret %s9
}

export func @pir_run_checks() -> i16 cc "c" nounwind {
.entry:
    %r1 = call @c_sum5(10, 20, 30, 40, 50)
    %ok1 = cmp_eq.i16 %r1, 150
    br %ok1, .t2, .fail(10)

.t2:
    %s = alloca @S6
    call @c_make_s6(%s, 5, 15, 25)
    %r2 = call @c_take_s6(7, %s)
    %ok2 = cmp_eq.i16 %r2, 52
    br %ok2, .t3, .fail(11)

.t3:
    %a = const.i16 12
    %b = const.i32 100030
    %c = const.i16 18
    %r3 = call @c_sum_va(5, %a, %b, %c)
    // 5 + 12 + (int16_t)100030 + 18 = 35 + (-31042) = -31007
    %ok3 = cmp_eq.i16 %r3, -31007
    br %ok3, .pass, .fail(12)

.pass:
    ret 0

.fail(%code: i16):
    ret %code
}
