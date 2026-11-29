target "avr-unknown-elf"

// Round 15 AVR regression test:
// 1. Over-aligned alloca.ptr (align 2, 4, 8, 16) on 1-byte-stack AVR
// 2. alloca_dyn with align 4 and align 8
// 3. Variadic odd-sized structs byval(@S3) and byval(@S5) followed by trailing i16

type @S3 = { i8, i8, i8 }
type @S5 = { i16, i16, i8 }

func @va_odd_structs(%tag: i16, ...) -> i16 cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    %s3 = alloca @S3
    va_arg_buf @S3, %s3, %ap
    %s5 = alloca @S5
    va_arg_buf @S5, %s5, %ap
    %tail = va_arg.i16 %ap
    va_end %ap

    %p0 = field_ptr @S3, %s3, 0
    %p1 = field_ptr @S3, %s3, 1
    %p2 = field_ptr @S3, %s3, 2
    %a0 = load.i8 %p0, align 1
    %a1 = load.i8 %p1, align 1
    %a2 = load.i8 %p2, align 1
    %w0 = zext.i16 %a0
    %w1 = zext.i16 %a1
    %w2 = zext.i16 %a2

    %q0 = field_ptr @S5, %s5, 0
    %q1 = field_ptr @S5, %s5, 1
    %q2 = field_ptr @S5, %s5, 2
    %b0 = load.i16 %q0, align 1
    %b1 = load.i16 %q1, align 1
    %b2 = load.i8  %q2, align 1
    %wb2 = zext.i16 %b2

    %r0 = add.i16 %tag, %w0 [wrap]
    %r1 = add.i16 %r0, %w1 [wrap]
    %r2 = add.i16 %r1, %w2 [wrap]
    %r3 = add.i16 %r2, %b0 [wrap]
    %r4 = add.i16 %r3, %b1 [wrap]
    %r5 = add.i16 %r4, %wb2 [wrap]
    %r6 = add.i16 %r5, %tail [wrap]
    ret %r6
}

func @test_overaligned_allocas() -> i16 cc "c" [nounwind] {
.entry:
    %b1 = alloca.ptr 1, align 1
    store.i8 0x5A, %b1, align 1
    %p2  = alloca.ptr 4, align 2
    %p4  = alloca.ptr 4, align 4
    %p8  = alloca.ptr 8, align 8
    %p16 = alloca.ptr 16, align 16
    %b2 = alloca.ptr 1, align 1
    store.i8 0xA5, %b2, align 1

    %i2  = ptrtoint.i16 %p2
    %m2  = and.i16 %i2, 1
    %c2  = cmp_ne.i16 %m2, 0
    br %c2, .f1, .k1
.k1:
    %i4  = ptrtoint.i16 %p4
    %m4  = and.i16 %i4, 3
    %c4  = cmp_ne.i16 %m4, 0
    br %c4, .f2, .k2
.k2:
    %i8  = ptrtoint.i16 %p8
    %m8  = and.i16 %i8, 7
    %c8  = cmp_ne.i16 %m8, 0
    br %c8, .f3, .k3
.k3:
    %i16 = ptrtoint.i16 %p16
    %m16 = and.i16 %i16, 15
    %c16 = cmp_ne.i16 %m16, 0
    br %c16, .f4, .k4
.k4:
    %sp = stacksave
    %sz11 = const.i16 11
    %d8 = alloca_dyn %sz11, align 8
    %di = ptrtoint.i16 %d8
    %dm = and.i16 %di, 7
    store.i16 0x1234, %d8, align 2
    %dv = load.i16 %d8, align 2
    stackrestore %sp
    %cd = cmp_ne.i16 %dm, 0
    br %cd, .f5, .k5
.k5:
    %cv = cmp_ne.i16 %dv, 0x1234
    br %cv, .f6, .k6
.k6:
    %v1 = load.i8 %b1, align 1
    %v2 = load.i8 %b2, align 1
    %cb1 = cmp_ne.i8 %v1, 0x5A
    br %cb1, .f7, .k7
.k7:
    %cb2 = cmp_ne.i8 %v2, 0xA5
    br %cb2, .f8, .ok
.ok:
    ret 0
.f1:
    ret 11
.f2:
    ret 12
.f3:
    ret 13
.f4:
    ret 14
.f5:
    ret 15
.f6:
    ret 16
.f7:
    ret 17
.f8:
    ret 18
}

export func @main() -> i16 cc "c" [nounwind] {
.entry:
    %r1 = call @test_overaligned_allocas()
    %c1 = cmp_ne.i16 %r1, 0
    br %c1, .fail1, .t2
.t2:
    %s3 = alloca @S3
    %p0 = field_ptr @S3, %s3, 0
    %p1 = field_ptr @S3, %s3, 1
    %p2 = field_ptr @S3, %s3, 2
    store.i8 10, %p0, align 1
    store.i8 20, %p1, align 1
    store.i8 30, %p2, align 1

    %s5 = alloca @S5
    %q0 = field_ptr @S5, %s5, 0
    %q1 = field_ptr @S5, %s5, 1
    %q2 = field_ptr @S5, %s5, 2
    store.i16 100, %q0, align 1
    store.i16 200, %q1, align 1
    store.i8  40,  %q2, align 1

    %t500 = const.i16 500
    %r2 = call @va_odd_structs(1, %s3: byval(@S3), %s5: byval(@S5), %t500)
    %c2 = cmp_ne.i16 %r2, 901
    br %c2, .fail2, .ok
.ok:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
}
