; OPT_LEVEL: -O3
; EXPECT_RET: 0
; Verify bulk-mem SROA safety at -O3:
; 1) Non-zero memset fill byte (0x01) must NOT be folded to zero.
; 2) Partial slice overlap with memset must NOT corrupt untouched bytes.
; 3) memmove from partially-uninitialized source alloca must NOT read uninit bytes
;    (verified under pirc --interp sanitizer).

.target "aarch64-apple-darwin"

.proc extern @memset (%dst: ptr, %c: i32, %n: i64) : ptr, cc "c"
.proc extern @memmove (%dst: ptr, %src: ptr, %n: i64) : ptr, cc "c"

.proc @test_nonzero_memset () : i32, cc "c", noinline
entry:
    %buf = alloca.ptr 16, align 4
    call @memset(%buf, 1, 16) [nounwind]
    %p1 = ptr_add.i64 %buf, 4
    %v = load.i32 %p1, align 4
    ; 0x01010101 = 16843009
    %ok = cmp_eq.i32 %v, 16843009
    %r = zext.i32 %ok
    ret %r
.endproc

.proc @test_partial_overlap_memset () : i32, cc "c", noinline
entry:
    %buf = alloca.ptr 16, align 8
    store.i64 305419896, %buf, align 8 ; 0x12345678
    %p2 = ptr_add.i64 %buf, 2
    ; Zero only bytes [2..6), partially overlapping the i64 at [0..8).
    call @memset(%p2, 0, 4) [nounwind]
    %v = load.i64 %buf, align 8
    ; Little-endian: low 2 bytes 0x5678 (= 22136) preserved, bytes 2..5 zeroed.
    %ok = cmp_eq.i64 %v, 22136
    %r = zext.i32 %ok
    ret %r
.endproc

.proc @test_partial_uninit_memmove () : i32, cc "c", noinline
entry:
    %src = alloca.ptr 32, align 8
    %dst = alloca.ptr 32, align 8
    ; Only initialize bytes [0..8) of %src; bytes [8..32) stay uninitialized.
    store.i64 42, %src, align 8
    call @memmove(%dst, %src, 32) [nounwind]
    ; Overwrite [8..16) of %dst before reading it; must never load uninit [8..16) of %src.
    %d1 = ptr_add.i64 %dst, 8
    store.i64 99, %d1, align 8
    %a = load.i64 %dst, align 8
    %b = load.i64 %d1, align 8
    %s = add.i64 %a, %b
    %ok = cmp_eq.i64 %s, 141
    %r = zext.i32 %ok
    ret %r
.endproc

.proc @main () : i32, cc "c"
entry:
    %r1 = call @test_nonzero_memset()
    %b1 = cmp_ne.i32 %r1, 1
    br %b1, fail, c2
c2:
    %r2 = call @test_partial_overlap_memset()
    %b2 = cmp_ne.i32 %r2, 1
    br %b2, fail, c3
c3:
    %r3 = call @test_partial_uninit_memmove()
    %b3 = cmp_ne.i32 %r3, 1
    br %b3, fail, ok
ok:
    ret 0
fail:
    ret 1
.endproc
