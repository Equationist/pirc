target "thumbv6m-none-eabi"

// Audit C4 Thumb-1 regression test:
// est_branch_dist in thumb1_asm.c must account for already-flushed .ltorg pools on
// backward branches. Here, entry accumulates ~64 distinct 32-bit constants (lit_est_bytes
// just under 420), then enters a compact loop where a few more constants trigger
// maybe_flush_ltorg mid-loop (~260B pool), pushing the backward b<cc> past -256B!

func @ltorg_flushed_in_loop(%x: i32, %n: i32) -> i32 noinline nounwind {
.entry:
    %a0  = xor.i32 %x, 305419896
    %a1  = add.i32 %a0, 305419897
    %a2  = xor.i32 %a1, 305419898
    %a3  = add.i32 %a2, 305419899
    %a4  = xor.i32 %a3, 305419900
    %a5  = add.i32 %a4, 305419901
    %a6  = xor.i32 %a5, 305419902
    %a7  = add.i32 %a6, 305419903
    %a8  = xor.i32 %a7, 305419904
    %a9  = add.i32 %a8, 305419905
    %a10 = xor.i32 %a9, 305419906
    %a11 = add.i32 %a10, 305419907
    %a12 = xor.i32 %a11, 305419908
    %a13 = add.i32 %a12, 305419909
    %a14 = xor.i32 %a13, 305419910
    %a15 = add.i32 %a14, 305419911
    %a16 = xor.i32 %a15, 305419912
    %a17 = add.i32 %a16, 305419913
    %a18 = xor.i32 %a17, 305419914
    %a19 = add.i32 %a18, 305419915
    %a20 = xor.i32 %a19, 305419916
    %a21 = add.i32 %a20, 305419917
    %a22 = xor.i32 %a21, 305419918
    %a23 = add.i32 %a22, 305419919
    %a24 = xor.i32 %a23, 305419920
    %a25 = add.i32 %a24, 305419921
    %a26 = xor.i32 %a25, 305419922
    %a27 = add.i32 %a26, 305419923
    %a28 = xor.i32 %a27, 305419924
    %a29 = add.i32 %a28, 305419925
    %a30 = xor.i32 %a29, 305419926
    %a31 = add.i32 %a30, 305419927
    %a32 = xor.i32 %a31, 305419928
    %a33 = add.i32 %a32, 305419929
    %a34 = xor.i32 %a33, 305419930
    %a35 = add.i32 %a34, 305419931
    %a36 = xor.i32 %a35, 305419932
    %a37 = add.i32 %a36, 305419933
    %a38 = xor.i32 %a37, 305419934
    %a39 = add.i32 %a38, 305419935
    %a40 = xor.i32 %a39, 305419936
    %a41 = add.i32 %a40, 305419937
    %a42 = xor.i32 %a41, 305419938
    %a43 = add.i32 %a42, 305419939
    %a44 = xor.i32 %a43, 305419940
    %a45 = add.i32 %a44, 305419941
    %a46 = xor.i32 %a45, 305419942
    %a47 = add.i32 %a46, 305419943
    %a48 = xor.i32 %a47, 305419944
    %a49 = add.i32 %a48, 305419945
    jmp .loop(%a49, %n)

.loop(%acc: i32, %cnt: i32):
    %b0 = xor.i32 %acc, 305419956
    %b1 = add.i32 %b0, 305419957
    %b2 = xor.i32 %b1, 305419958
    %b3 = add.i32 %b2, 305419959
    %b4 = xor.i32 %b3, 305419960
    %b5 = add.i32 %b4, 305419961
    %b6 = xor.i32 %b5, 305419962
    %b7 = add.i32 %b6, 305419963
    %b8 = xor.i32 %b7, 305419964
    %b9 = add.i32 %b8, 305419965
    %ncnt = sub.i32 %cnt, 1
    %more = cmp_ne.i32 %ncnt, 0
    br %more, .loop(%b9, %ncnt), .done

.done:
    ret %b9
}

// Secondary: Peephole 3 rsb #1 guard on Thumb-1 as well.
func @rsb_one_check(%s: i32) -> i32 noinline nounwind {
.e:
    %r = and.i32 %s, 65535
    %s2 = sub.i32 1, %r
    %t = sub.i32 %s2, 1
    %r2 = and.i32 %t, 65535
    %hi = shl.i32 %r2, 16
    %lo = and.i32 %s2, 65535
    %res = or.i32 %hi, %lo
    ret %res
}

export func @main() -> i32 {
.e:
    %r1 = call @ltorg_flushed_in_loop(42: i32, 3: i32)
    %r2 = call @ltorg_flushed_in_loop(42: i32, 3: i32)
    %ok1 = cmp_eq.i32 %r1, %r2
    br %ok1, .t2, .fail(1)

.t2:
    %rp = call @rsb_one_check(5: i32)
    %ok2 = cmp_eq.i32 %rp, -262148
    br %ok2, .ok, .fail(2)

.ok:
    ret 0

.fail(%code: i32):
    ret %code
}
