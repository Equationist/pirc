.target "riscv64-unknown-elf"

.proc @clobber_regs (%x: i64) : i64, nounwind, noinline
entry:
    %r = add.i64 %x, 1
    ret %r
.endproc

.proc export @switch_spilled_idx (%idx: i32, %seed: i64) : i64, nounwind, noinline
entry:
    %v0 = add.i64 %seed, 1
    %v1 = add.i64 %v0, 2
    %v2 = add.i64 %v1, 3
    %v3 = add.i64 %v2, 4
    %v4 = add.i64 %v3, 5
    %v5 = add.i64 %v4, 6
    %v6 = add.i64 %v5, 7
    %v7 = add.i64 %v6, 8
    %v8 = add.i64 %v7, 9
    %v9 = add.i64 %v8, 10
    %v10 = add.i64 %v9, 11
    %v11 = add.i64 %v10, 12
    %v12 = add.i64 %v11, 13
    %v13 = add.i64 %v12, 14
    %v14 = add.i64 %v13, 15
    %v15 = add.i64 %v14, 16
    %v16 = add.i64 %v15, 17
    %v17 = add.i64 %v16, 18
    %v18 = add.i64 %v17, 19
    %v19 = add.i64 %v18, 20
    %c = call @clobber_regs(%v19)
    switch.i32 %idx, def
        .case 0, c0
        .case 1, c1
        .case 2, c2
        .case 3, c3
        .case 4, c4
        .case 5, c5
        .case 6, c6
        .case 7, c7
    .endswitch
c0:
    %r0 = add.i64 %v0, %v1
    jmp join(%r0)
c1:
    %r1 = add.i64 %v2, %v3
    jmp join(%r1)
c2:
    %r2 = add.i64 %v4, %v5
    jmp join(%r2)
c3:
    %r3 = add.i64 %v6, %v7
    jmp join(%r3)
c4:
    %r4 = add.i64 %v8, %v9
    jmp join(%r4)
c5:
    %r5 = add.i64 %v10, %v11
    jmp join(%r5)
c6:
    %r6 = add.i64 %v12, %v13
    jmp join(%r6)
c7:
    %r7 = add.i64 %v14, %v15
    jmp join(%r7)
def:
    %rd = add.i64 %v16, %v17
    jmp join(%rd)
join (%picked: i64):
    %s0 = add.i64 %picked, %v0
    %s1 = add.i64 %s0, %v1
    %s2 = add.i64 %s1, %v2
    %s3 = add.i64 %s2, %v3
    %s4 = add.i64 %s3, %v4
    %s5 = add.i64 %s4, %v5
    %s6 = add.i64 %s5, %v6
    %s7 = add.i64 %s6, %v7
    %s8 = add.i64 %s7, %v8
    %s9 = add.i64 %s8, %v9
    %s10 = add.i64 %s9, %v10
    %s11 = add.i64 %s10, %v11
    %s12 = add.i64 %s11, %v12
    %s13 = add.i64 %s12, %v13
    %s14 = add.i64 %s13, %v14
    %s15 = add.i64 %s14, %v15
    %s16 = add.i64 %s15, %v16
    %s17 = add.i64 %s16, %v17
    %s18 = add.i64 %s17, %v18
    %s19 = add.i64 %s18, %v19
    %res = add.i64 %s19, %c
    ret %res
.endproc

.proc @check_li64_edges (%x: i64) : i64, nounwind, noinline
entry:
    %c0 = const.i64 9223372036854775807
    %c1 = const.i64 9223372036854773760
    %c2 = const.i64 9223372036854773759
    %c3 = const.i64 -9223372036854775808
    %c4 = const.i64 -9223372036854773761
    %t0 = xor.i64 %x, %c0
    %t1 = add.i64 %t0, %c1
    %t2 = xor.i64 %t1, %c2
    %t3 = add.i64 %t2, %c3
    %t4 = xor.i64 %t3, %c4
    ret %t4
.endproc

.proc @branch_over_many_li64 (%skip: i32, %acc: i64) : i64, nounwind, noinline
entry:
    %cond = cmp_ne.i32 %skip, 0
    br %cond, done(%acc), work
work:
    %a00 = xor.i64 %acc, 1229782938247303441
    %a01 = add.i64 %a00, 1311768467463790321
    %a02 = xor.i64 %a01, 2541551405711093523
    %a03 = add.i64 %a02, 3771334343958393141
    %a04 = xor.i64 %a03, 5001117282205635415
    %a05 = add.i64 %a04, 6230900220451960185
    %a06 = xor.i64 %a05, 7460683158683604891
    %a07 = add.i64 %a06, 8690466096680368573
    %a08 = xor.i64 %a07, 1234605616436508553
    %a09 = add.i64 %a08, 2464388554683811995
    %a10 = xor.i64 %a09, 3694171492931115437
    %a11 = add.i64 %a10, 4923954431178418879
    %a12 = xor.i64 %a11, 6153737369425722321
    %a13 = add.i64 %a12, 7383520307673025763
    %a14 = xor.i64 %a13, 8613303245920329205
    %a15 = add.i64 %a14, 1393753992385309921
    %a16 = xor.i64 %a15, 2623536861340474323
    %a17 = add.i64 %a16, 3853319799587777765
    %a18 = xor.i64 %a17, 5083101638323453431
    %a19 = add.i64 %a18, 6312884576570756617
    %a20 = xor.i64 %a19, 7542649922632015643
    %a21 = add.i64 %a20, 8772432860879314989
    %a22 = xor.i64 %a21, 1885667171979194497
    %a23 = add.i64 %a22, 3115450110225449363
    %a24 = xor.i64 %a23, 4345233048204317349
    %a25 = add.i64 %a24, 5575015917732144055
    %a26 = xor.i64 %a25, 6804781263793403081
    %a27 = add.i64 %a26, 8030060602413336027
    %a28 = xor.i64 %a27, 1812759625236509570
    %a29 = add.i64 %a28, 2897862217807659665
    %a30 = xor.i64 %a29, 3982964810378809763
    %a31 = add.i64 %a30, 5068067402949959861
    %a32 = xor.i64 %a31, 6153169995521114055
    %a33 = add.i64 %a32, 7238272588093312729
    %a34 = xor.i64 %a33, 8323375180932898795
    %a35 = add.i64 %a34, 1164523857695306883
    %a36 = xor.i64 %a35, 2394306795942610324
    %a37 = add.i64 %a36, 3624089734189913765
    %a38 = xor.i64 %a37, 4853872672437217206
    %a39 = add.i64 %a38, 6083655610684520647
    %a40 = xor.i64 %a39, 7313438548931824665
    %a41 = add.i64 %a40, 8543221487179128107
    %a42 = xor.i64 %a41, 1668079279560356225
    %a43 = add.i64 %a42, 2897862217807659667
    %a44 = xor.i64 %a43, 4127645156054963109
    %a45 = add.i64 %a44, 5357428094302266551
    %a46 = xor.i64 %a45, 6587211032549569993
    %a47 = add.i64 %a46, 7816993970796873435
    %a48 = xor.i64 %a47, 9046776909044176877
    %a49 = add.i64 %a48, 2246800662264969609
    %a50 = xor.i64 %a49, 3331903254836119707
    %a51 = add.i64 %a50, 4417005847407269805
    %a52 = xor.i64 %a51, 5502108439978419903
    %a53 = add.i64 %a52, 6587211032549570001
    %a54 = xor.i64 %a53, 7672313625120720099
    %a55 = add.i64 %a54, 8757416217691870197
    %a56 = xor.i64 %a55, 1239428294625713431
    %a57 = add.i64 %a56, 2469211232873016873
    %a58 = xor.i64 %a57, 3698994171120320315
    %a59 = add.i64 %a58, 4928777109367558477
    %a60 = xor.i64 %a59, 6158560047614861919
    %a61 = add.i64 %a60, 7388342985845453681
    %a62 = xor.i64 %a61, 8618125924092757123
    %a63 = add.i64 %a62, 1740419452398432901
    %a64 = xor.i64 %a63, 2970202390645736343
    %a65 = add.i64 %a64, 4199985328893039785
    %a66 = xor.i64 %a65, 5429768267140343227
    %a67 = add.i64 %a66, 6659551205387646669
    %a68 = xor.i64 %a67, 7889334143634950111
    %a69 = add.i64 %a68, 9119117081882400993
    %a70 = xor.i64 %a69, 1379285962112661899
    %a71 = add.i64 %a70, 2609068900359965341
    %a72 = xor.i64 %a71, 3838851838607268783
    %a73 = add.i64 %a72, 5068634776854572225
    %a74 = xor.i64 %a73, 6298417715101875667
    %a75 = add.i64 %a74, 7528200653349179109
    %a76 = xor.i64 %a75, 8757983591596486647
    %a77 = add.i64 %a76, 1890206163216040227
    %a78 = xor.i64 %a77, 3119989101449782085
    %a79 = add.i64 %a78, 4349772039428650071
    %a80 = xor.i64 %a79, 5579554908956476777
    %a81 = add.i64 %a80, 6809320255017735803
    %a82 = xor.i64 %a81, 8034599593637668749
    %a83 = add.i64 %a82, 8111461027278125215
    %a84 = xor.i64 %a83, 1523966307788815245
    %a85 = add.i64 %a84, 2753749246036118687
    %a86 = xor.i64 %a85, 3983532184283422129
    %a87 = add.i64 %a86, 5213315122530725571
    %a88 = xor.i64 %a87, 6443098060778029013
    %a89 = add.i64 %a88, 7672880999025330919
    %a90 = xor.i64 %a89, 8902663937272249337
    %a91 = add.i64 %a90, 2030347517385863811
    %a92 = xor.i64 %a91, 3260130386913690517
    %a93 = add.i64 %a92, 4489895732974949543
    %a94 = xor.i64 %a93, 5715175071594882489
    %a95 = add.i64 %a94, 5792036505235338955
    %a96 = xor.i64 %a95, 7021819443482642397
    %a97 = add.i64 %a96, 8251602381729945839
    %a98 = xor.i64 %a97, 1817298616473408497
    %a99 = add.i64 %a98, 3047081554720711683
    %b00 = xor.i64 %a99, 4276864492968015125
    %b01 = add.i64 %b00, 5506647431215253031
    %b02 = xor.i64 %b01, 6736430369462556473
    %b03 = add.i64 %b02, 7966213307693082699
    %b04 = xor.i64 %b03, 9195996250235353437
    %b05 = add.i64 %b04, 1317327296700911907
    %b06 = xor.i64 %b05, 2547110234948215349
    %b07 = add.i64 %b06, 3776893173195518791
    %b08 = xor.i64 %b07, 5006676111442822233
    %b09 = add.i64 %b08, 6236459049673348459
    %b10 = xor.i64 %b09, 7466241987920651901
    %b11 = add.i64 %b10, 8696024926167955343
    %b12 = xor.i64 %b11, 1855357332167264417
    %b13 = add.i64 %b12, 3080636670786148787
    %b14 = xor.i64 %b13, 4310419609033452229
    %b15 = add.i64 %b14, 5540184950799743959
    %b16 = xor.i64 %b15, 6769967889047047401
    %b17 = add.i64 %b16, 7927693232987987451
    %b18 = xor.i64 %b17, 9157475071723662861
    %b19 = add.i64 %b18, 1163885904396713759
    %b20 = xor.i64 %b19, 2393387367667302449
    %b21 = add.i64 %b20, 3623170305914605891
    %b22 = xor.i64 %b21, 4852953244161909333
    %b23 = add.i64 %b22, 6082736182409212775
    %b24 = xor.i64 %b23, 7312519120656516217
    %b25 = add.i64 %b24, 8542302058887042443
    %b26 = xor.i64 %b25, 1701634464886417053
    %b27 = add.i64 %b26, 2931417403133720495
    %b28 = xor.i64 %b27, 4161200341380958401
    %b29 = add.i64 %b28, 5386479679999842771
    jmp done(%b29)
done (%out: i64):
    ret %out
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r0 = call @switch_spilled_idx(0: i32, 10: i64)
    %r1 = call @switch_spilled_idx(1: i32, 10: i64)
    %r2 = call @switch_spilled_idx(2: i32, 10: i64)
    %r3 = call @switch_spilled_idx(3: i32, 10: i64)
    %r4 = call @switch_spilled_idx(4: i32, 10: i64)
    %r5 = call @switch_spilled_idx(5: i32, 10: i64)
    %r6 = call @switch_spilled_idx(6: i32, 10: i64)
    %r7 = call @switch_spilled_idx(7: i32, 10: i64)
    %rd = call @switch_spilled_idx(99: i32, 10: i64)
    %rn = call @switch_spilled_idx(-1: i32, 10: i64)
    %ok0 = cmp_ne.i64 %r0, %rd
    br %ok0, chk1, fail1
chk1:
    %ok1 = cmp_ne.i64 %r1, %rd
    br %ok1, chk2, fail1
chk2:
    %ok2 = cmp_ne.i64 %r2, %rd
    br %ok2, chk3, fail1
chk3:
    %ok3 = cmp_ne.i64 %r3, %rd
    br %ok3, chk4, fail1
chk4:
    %ok4 = cmp_ne.i64 %r4, %rd
    br %ok4, chk5, fail1
chk5:
    %ok5 = cmp_ne.i64 %r5, %rd
    br %ok5, chk6, fail1
chk6:
    %ok6 = cmp_ne.i64 %r6, %rd
    br %ok6, chk7, fail1
chk7:
    %ok7 = cmp_ne.i64 %r7, %rd
    br %ok7, chkn, fail1
chkn:
    %okn = cmp_eq.i64 %rn, %rd
    br %okn, chk_sum, fail1
chk_sum:
    %d0 = sub.i64 %r1, %r0
    %d1 = sub.i64 %r7, %r0
    %okd0 = cmp_eq.i64 %d0, 12
    br %okd0, chk_li64, fail2
chk_li64:
    %e0 = call @check_li64_edges(1311768467463790320: i64)
    %e1 = call @check_li64_edges(1311768467463790320: i64)
    %oke = cmp_eq.i64 %e0, %e1
    br %oke, chk_br, fail3
chk_br:
    %b_skip = call @branch_over_many_li64(1: i32, 42: i64)
    %ok_sk = cmp_eq.i64 %b_skip, 42
    br %ok_sk, chk_br2, fail4
chk_br2:
    %b_run = call @branch_over_many_li64(0: i32, 42: i64)
    %ok_rn = cmp_ne.i64 %b_run, 42
    br %ok_rn, pass, fail5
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
.endproc
