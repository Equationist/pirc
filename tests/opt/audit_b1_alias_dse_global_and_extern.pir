// OPT_LEVEL: -O2
// EXPECT_RET: 30
// EXPECT_LIR_CONTAINS: load.i32
// Regression (B1-3): pir_alias_query must resolve PirAlias chains and treat
// distinct extern globals conservatively (PIR_ALIAS_MAY) so DSE never drops
// live stores or forwards stale values across aliased globals.
target "aarch64-apple-darwin"

@g = global i32 = 1, align 4
@ga = alias @g

extern @ext_a = global i32
extern @ext_b = global i32

func @alias_store_load() -> i32 cc "internal" noinline nounwind {
.entry:
    %p1 = addr @g
    %p2 = addr @ga
    store.i32 10, %p1, align 4
    %x = load.i32 %p2, align 4
    store.i32 20, %p2, align 4
    %y = load.i32 %p1, align 4
    %s = add.i32 %x, %y
    ret %s
}

// Extern globals may alias across translation units; DSE must keep the load from @ext_a
// after storing to @ext_b rather than forwarding 1111.
export func @extern_globals_may_alias() -> i32 cc "c" noinline nounwind {
.entry:
    %pa = addr @ext_a
    %pb = addr @ext_b
    store.i32 1111, %pa, align 4
    store.i32 2222, %pb, align 4
    %v = load.i32 %pa, align 4
    ret %v
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r = call @alias_store_load()
    ret %r
}
