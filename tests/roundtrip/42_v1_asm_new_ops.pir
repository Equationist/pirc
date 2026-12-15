; PIR v1.0.0 assembly-styled syntax roundtrip test for new operations & constructs:
; copy.<T>, icvt_s.<I>, icvt_u.<I>, typed immediates on casts, ftrunc.<F>,
; .range_s/.range_u (including i128 ranges), ptr(1), array(4, i32),
; and variadic signext/zeroext call arguments.

.target "x86_64-unknown-linux-gnu"

.type @VecBox, struct
    .field array(4, i32)
    .field i32
.endtype

.rodata @rom_arr, array(4, i32), addrspace 1, align 4
    .i32 10, 20, 30, 40
.enddata

.rodata @fmt, align 1
    .bytes "%d %u %d %u\n", 0
.enddata

.proc extern @printf (%fmt: ptr, ...) : i32, cc "c"

.proc export @test_new_ops (%x: i32, %y: i64, %w: i128, %f32v: f32, %f64v: f64, %v: v4i32, %vf: v4f32, %romp: ptr(1)) : i32, cc "c"
entry:
    %c_i32 = copy.i32 %x
    %c_ptr = copy.ptr(1) %romp
    %c_imm = copy.f64 3.5
    %c_vec = copy.v4i32 %v

    %ic_s_wide = icvt_s.i64 %c_i32
    %ic_s_eq = icvt_s.i32 %c_i32
    %ic_s_nar = icvt_s.i16 %y
    %ic_u_wide = icvt_u.iptr %c_i32
    %ic_u_eq = icvt_u.i32 %c_i32
    %ic_u_nar = icvt_u.i8 %y
    %ic_s_imm = icvt_s.i64 -7: i32
    %ic_u_imm = icvt_u.i64 250: i8

    %sx = sext.i64 42: i32
    %zx = zext.i64 255: i8
    %tr = trunc.i16 1000: i32
    %sf = sitofp.f64 -5: i32
    %uf = uitofp.f32 10: i16
    %fs = fptosi.i32 3.75: f64
    %fu = fptoui.i32 3.75: f32
    %fe = fpext.f64 1.5: f32
    %fp = fptrunc.f32 1.5: f64
    %ip = inttoptr.ptr 0: i64
    %bc = bitcast.i32 1.0: f32

    %ft32 = ftrunc.f32 %f32v
    %ft64 = ftrunc.f64 %f64v
    %ftv = ftrunc.v4f32 %vf

    %rp = addr @rom_arr
    %rp2 = copy.ptr(1) %rp
    %rv = load.i32 %rp2, align 4
    %arr_slot = alloca array(4, i32), align 4
    %elem = elem_ptr i32, %arr_slot, %y
    store.i32 %rv, %elem, align 4
    %box = alloca @VecBox
    %bf0 = field_ptr @VecBox, %box, 0
    store.i32 %bc, %bf0, align 4

    %fmtp = addr @fmt
    %s16 = copy.i16 %ic_s_nar
    %u16 = copy.i16 %tr
    %pr = call @printf(%fmtp, 42: i8 signext, 200: i8 zeroext, %s16: i16 signext, %u16: i16 zeroext)

    switch.i32 %pr, sw128(0)
        .range_s -100, -1, sw128(1)
        .case 0, sw128(2)
        .range_u 1, 50, sw128(3)
    .endswitch
sw128 (%acc: i32):
    switch.i128 %w, done(%acc)
        .range_s -0x10000000000000000, -1, done(10)
        .case 0, done(20)
        .range_u 1, 0xffffffffffffffff, done(30)
        .range_u 0x10000000000000000, 0x20000000000000000, done(40)
    .endswitch
done (%res: i32):
    %out = add.i32 %res, %fs
    ret %out
.endproc
