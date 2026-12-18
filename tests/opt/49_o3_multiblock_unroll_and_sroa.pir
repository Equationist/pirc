; OPT_LEVEL: -O3
; EXPECT_LIR_FORBIDS: alloca.ptr
; EXPECT_LIR_FORBIDS: call @memset
; EXPECT_LIR_FORBIDS: call @memmove
; EXPECT_LIR_FORBIDS: inner_hdr
; EXPECT_LIR_FORBIDS: outer_hdr
; EXPECT_RET: 0

.target "aarch64-apple-darwin"

.rodata @init_row, align 8
    .bytes "\x01\x00\x00\x00\x00\x00\x00\x00\x02\x00\x00\x00\x00\x00\x00\x00\x03\x00\x00\x00\x00\x00\x00\x00\x04\x00\x00\x00\x00\x00\x00\x00\x05\x00\x00\x00\x00\x00\x00\x00\x06\x00\x00\x00\x00\x00\x00\x00\x07\x00\x00\x00\x00\x00\x00\x00"
.enddata

.proc extern @memset (%dst: ptr, %c: i32, %n: i64) : ptr, cc "c"
.proc extern @memmove (%dst: ptr, %src: ptr, %n: i64) : ptr, cc "c"

; 5x7 matrix of i64 (280 bytes, 35 slices > 16 / 256-byte O2 SROA caps):
; initialized with memset(0) + rodata memmove + alloca-to-alloca memmove,
; then updated by a triangular nested loop (i = 0..4, j = i+1..4).
; At -O3: multi-block unroll exposes constant offsets; bulk-mem SROA splits both
; 280-byte allocas into scalar SSA registers with zero allocas or bulk calls left.
.proc @triangular_sroa (%delta: i64) : i64, cc "c", noinline
entry:
    %src = alloca.ptr 280, align 8
    %arr = alloca.ptr 280, align 8
    call @memset(%src, 0, 280) [nounwind]
    %r = addr @init_row
    %p0 = ptr_add.i64 %src, 0
    call @memmove(%p0, %r, 56) [nounwind]
    %p1 = ptr_add.i64 %src, 56
    call @memmove(%p1, %r, 56) [nounwind]
    %p2 = ptr_add.i64 %src, 112
    call @memmove(%p2, %r, 56) [nounwind]
    %p3 = ptr_add.i64 %src, 168
    call @memmove(%p3, %r, 56) [nounwind]
    %p4 = ptr_add.i64 %src, 224
    call @memmove(%p4, %r, 56) [nounwind]
    ; Write %delta into slot (0, 0) so result is not purely constant-folded.
    store.i64 %delta, %src, align 8
    call @memmove(%arr, %src, 280) [nounwind]
    jmp outer_hdr(0, 0)

outer_hdr (%i: i64, %acc: i64):
    %j0 = add.i64 %i, 1
    %has_inner = cmp_lt_u.i64 %j0, 5
    br %has_inner, inner_hdr(%j0, %acc), outer_latch(%acc)

inner_hdr (%j: i64, %iacc: i64):
    %ioff = mul.i64 %i, 56
    %joff = mul.i64 %j, 56
    %pi = ptr_add.i64 %arr, %ioff
    %pj = ptr_add.i64 %arr, %joff
    %vi = load.i64 %pi, align 8
    %vj = load.i64 %pj, align 8
    %pi6 = ptr_add.i64 %pi, 48
    %vi6 = load.i64 %pi6, align 8
    %sum = add.i64 %vi, %vj
    %sum2 = add.i64 %sum, %vi6
    %nacc = add.i64 %iacc, %sum2
    %nvj = add.i64 %vj, 1
    store.i64 %nvj, %pj, align 8
    %jn = add.i64 %j, 1
    %jc = cmp_lt_u.i64 %jn, 5
    br %jc, inner_hdr(%jn, %nacc), outer_latch(%nacc)

outer_latch (%lacc: i64):
    br %has_inner, outer_hdr(%j0, %lacc), done(%lacc)

done (%res: i64):
    ; Also read an untouched slice initialized by memmove to verify preservation.
    %p4_3 = ptr_add.i64 %arr, 248
    %v4_3 = load.i64 %p4_3, align 8
    %out = add.i64 %res, %v4_3
    ret %out
.endproc

; Duplicate block parameters: both %a and %b receive identical incoming operands
; on every edge; DCE deduplicates them cleanly.
.proc @dup_params (%n: i64, %x: i64) : i64, cc "c", noinline
entry:
    jmp loop(0, %x, %x)
loop (%i: i64, %a: i64, %b: i64):
    %next_a = add.i64 %a, %b
    %ni = add.i64 %i, 1
    %c = cmp_lt_u.i64 %ni, %n
    br %c, loop(%ni, %next_a, %next_a), exit(%next_a)
exit (%r: i64):
    ret %r
.endproc

.proc @main () : i32, cc "c"
entry:
    ; For delta=10:
    ; Initial row[0][0]=10, row[1..4][0]=1, row[0..4][6]=7, row[4][3]=4.
    ; Pairs (i,j):
    ; i=0: (0,1)->10+1+7=18 (r1=2), (0,2)->10+1+7=18 (r2=2), (0,3)->10+1+7=18 (r3=2), (0,4)->10+1+7=18 (r4=2) => 72
    ; i=1: (1,2)->2+2+7=11 (r2=3), (1,3)->2+2+7=11 (r3=3), (1,4)->2+2+7=11 (r4=3) => 33
    ; i=2: (2,3)->3+3+7=13 (r3=4), (2,4)->3+3+7=13 (r4=4) => 26
    ; i=3: (3,4)->4+4+7=15 (r4=5) => 15
    ; Total = 72+33+26+15 = 146; plus row[4][3]=4 => 150.
    %t1 = call @triangular_sroa(10)
    %ok1 = cmp_ne.i64 %t1, 150
    br %ok1, fail, next1
next1:
    ; dup_params(3, 5): 5 -> 10 -> 20 -> 40
    %t2 = call @dup_params(3, 5)
    %ok2 = cmp_ne.i64 %t2, 40
    br %ok2, fail, pass
pass:
    ret 0
fail:
    ret 1
.endproc
