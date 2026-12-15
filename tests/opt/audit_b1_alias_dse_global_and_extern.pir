; OPT_LEVEL: -O2
; EXPECT_RET: 30
; EXPECT_LIR_CONTAINS: load.i32
; Regression (B1-3): pir_alias_query must resolve PirAlias chains and treat
; distinct extern globals conservatively (PIR_ALIAS_MAY) so DSE never drops
; live stores or forwards stale values across aliased globals.
.target "aarch64-apple-darwin"

.data @g, i32, align 4
    .i32 1
.enddata
.data extern @ext_a, i32
.data extern @ext_b, i32

.alias @ga, @g

.proc @alias_store_load () : i32, nounwind, noinline
entry:
    %p1 = addr @g
    %p2 = addr @ga
    store.i32 10, %p1, align 4
    %x = load.i32 %p2, align 4
    store.i32 20, %p2, align 4
    %y = load.i32 %p1, align 4
    %s = add.i32 %x, %y
    ret %s
.endproc

.proc export @extern_globals_may_alias () : i32, cc "c", nounwind, noinline
entry:
    %pa = addr @ext_a
    %pb = addr @ext_b
    store.i32 1111, %pa, align 4
    store.i32 2222, %pb, align 4
    %v = load.i32 %pa, align 4
    ret %v
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @alias_store_load()
    ret %r
.endproc
