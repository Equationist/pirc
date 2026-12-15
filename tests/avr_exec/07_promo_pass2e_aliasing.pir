; Regression test for AVR ISel Pass 2e (promoted load zero-copy aliasing):
; Verifies that cross-block real uses via AVR_SYNTH_FSHR16I, AVR_SYNTH_ADD_CY,
; and folded PTR_ADD bases are tracked soundly so a promoted load is never
; aliased across a subsequent store to the same promoted slot.

.target "avr-unknown-elf"

.type @Pair16, struct
    .field i16
    .field i16
.endtype
.type @PairPtr, struct
    .field ptr
    .field i16
.endtype

.rodata @arr1, align 1
    .i16 11, 22
.enddata
.rodata @arr2, align 1
    .i16 33, 44
.enddata

.proc @test_promo_fshr (%out: retbuf(@Pair16), %a: i16, %b: i16, %newv: i16, %c1: i8, %c2: i8) : void, cc "c", nounwind, noinline
entry:
    %p0 = field_ptr @Pair16, %out, 0
    %p1 = field_ptr @Pair16, %out, 1
    br %c1, init1, init2
init1:
    store.i16 %a, %p0, align 1
    jmp mid
init2:
    store.i16 %b, %p0, align 1
    jmp mid
mid:
    %old = load.i16 %p0, align 1
    %s = shr.i16 %old, 4
    %t = shl.i16 %b, 12
    br %c2, b1, b2
b1:
    store.i16 %newv, %p0, align 1
    %r = or.i16 %s, %t
    store.i16 %r, %p1, align 1
    ret
b2:
    store.i16 %b, %p0, align 1
    store.i16 %a, %p1, align 1
    ret
.endproc

.proc @test_promo_addcy (%out: retbuf(@Pair16), %a: i16, %b: i16, %h0: i16, %newv: i16, %c1: i8, %c2: i8) : void, cc "c", nounwind, noinline
entry:
    %p0 = field_ptr @Pair16, %out, 0
    %p1 = field_ptr @Pair16, %out, 1
    br %c1, init1, init2
init1:
    store.i16 %a, %p0, align 1
    jmp mid
init2:
    store.i16 %b, %p0, align 1
    jmp mid
mid:
    %old = load.i16 %p0, align 1
    %lt = cmp_lt_u.i16 %old, %b
    %z = zext.i16 %lt
    br %c2, b1, b2
b1:
    store.i16 %newv, %p0, align 1
    %r = add.i16 %h0, %z
    store.i16 %r, %p1, align 1
    ret
b2:
    store.i16 %b, %p0, align 1
    store.i16 %h0, %p1, align 1
    ret
.endproc

.proc @test_promo_ptradd (%out: retbuf(@PairPtr), %a1: ptr, %a2: ptr, %c1: i8, %c2: i8) : void, cc "c", nounwind, noinline
entry:
    %p0 = field_ptr @PairPtr, %out, 0
    %p1 = field_ptr @PairPtr, %out, 1
    br %c1, init1, init2
init1:
    store.ptr %a1, %p0, align 1
    jmp mid
init2:
    store.ptr %a2, %p0, align 1
    jmp mid
mid:
    %oldp = load.ptr %p0, align 1
    %q = ptr_add.i16 %oldp, 2
    br %c2, b1, b2
b1:
    store.ptr %a2, %p0, align 1
    %v = load.i16 %q, align 1
    store.i16 %v, %p1, align 1
    ret
b2:
    store.ptr %a2, %p0, align 1
    store.i16 0, %p1, align 1
    ret
.endproc

.proc export @main () : i16, cc "c", nounwind
entry:
    %r1 = alloca @Pair16
    call @test_promo_fshr(%r1, 4656, 10, 22128, 1, 1)
    %r1p0 = field_ptr @Pair16, %r1, 0
    %r1p1 = field_ptr @Pair16, %r1, 1
    %r1v0 = load.i16 %r1p0, align 1
    %r1v1 = load.i16 %r1p1, align 1
    %ok1a = cmp_eq.i16 %r1v0, 22128
    %ok1b = cmp_eq.i16 %r1v1, -24285
    %ok1 = and.i8 %ok1a, %ok1b
    br %ok1, t2, fail(1)
t2:
    %r2 = alloca @Pair16
    call @test_promo_addcy(%r2, 10, 20, 100, 50, 1, 1)
    %r2p0 = field_ptr @Pair16, %r2, 0
    %r2p1 = field_ptr @Pair16, %r2, 1
    %r2v0 = load.i16 %r2p0, align 1
    %r2v1 = load.i16 %r2p1, align 1
    %ok2a = cmp_eq.i16 %r2v0, 50
    %ok2b = cmp_eq.i16 %r2v1, 101
    %ok2 = and.i8 %ok2a, %ok2b
    br %ok2, t3, fail(2)
t3:
    %r3 = alloca @PairPtr
    %a1 = addr @arr1
    %a2 = addr @arr2
    call @test_promo_ptradd(%r3, %a1, %a2, 1, 1)
    %r3p1 = field_ptr @PairPtr, %r3, 1
    %r3v1 = load.i16 %r3p1, align 1
    %ok3 = cmp_eq.i16 %r3v1, 22
    br %ok3, pass, fail(3)
pass:
    ret 0
fail (%code: i16):
    ret %code
.endproc
