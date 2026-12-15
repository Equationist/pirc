; Regression test for D2 SPARC64 subword atomic_cmpxchg (i8 and i16):
; verifies single-load CAS across all big-endian byte/halfword lanes (success & failure)
; without disturbing neighboring lanes in the containing 32-bit word.
.target "sparc64-unknown-elf"

.data @word_buf, i32, align 4
    .i32 287454020
.enddata

.proc @cas_byte (%p: ptr, %exp: i8, %des: i8) : i32, cc "c", nounwind, noinline
entry:
    %old, %ok = atomic_cmpxchg.i8 %p, %exp, %des [seq_cst, seq_cst]
    %old32 = zext.i32 %old
    %ok32 = zext.i32 %ok
    %hi = shl.i32 %ok32, 8
    %res = or.i32 %hi, %old32
    ret %res
.endproc

.proc @cas_half (%p: ptr, %exp: i16, %des: i16) : i32, cc "c", nounwind, noinline
entry:
    %old, %ok = atomic_cmpxchg.i16 %p, %exp, %des [seq_cst, seq_cst]
    %old32 = zext.i32 %old
    %ok32 = zext.i32 %ok
    %hi = shl.i32 %ok32, 16
    %res = or.i32 %hi, %old32
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %base = addr @word_buf
    %r0 = call @cas_byte(%base, 18, 170)
    %ok0 = cmp_eq.i32 %r0, 17
    br %ok0, c1, fail1
c1:
    %r1 = call @cas_byte(%base, 17, 170)
    %ok1 = cmp_eq.i32 %r1, 273
    br %ok1, c2, fail2
c2:
    %p2 = ptr_add.i64 %base, 2
    %r2 = call @cas_byte(%p2, 51, 204)
    %ok2 = cmp_eq.i32 %r2, 307
    br %ok2, c3, fail3
c3:
    %p3 = ptr_add.i64 %base, 3
    %r3 = call @cas_byte(%p3, 68, 221)
    %ok3 = cmp_eq.i32 %r3, 324
    br %ok3, c4, fail4
c4:
    %w1 = load.i32 %base, align 4
    %ok4 = cmp_eq.i32 %w1, -1440559907
    br %ok4, c5, fail5
c5:
    %r5 = call @cas_half(%base, 0, 4660)
    %ok5 = cmp_eq.i32 %r5, 43554
    br %ok5, c6, fail6
c6:
    %r6 = call @cas_half(%base, -21982, 4660)
    %ok6 = cmp_eq.i32 %r6, 109090
    br %ok6, c7, fail7
c7:
    %r7 = call @cas_half(%p2, -13091, 22136)
    %ok7 = cmp_eq.i32 %r7, 117981
    br %ok7, c8, fail8
c8:
    %w2 = load.i32 %base, align 4
    %ok8 = cmp_eq.i32 %w2, 305419896
    br %ok8, pass, fail9
pass:
    ret 0
fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
fail4:
    ret 4
fail5:
    ret 5
fail6:
    ret 6
fail7:
    ret 7
fail8:
    ret 8
fail9:
    ret 9
.endproc
