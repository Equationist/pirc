.target "aarch64-apple-darwin"

.type @A, struct
    .field i32
    .field i32
.endtype
.type @B, struct
    .field i64
    .field i64
.endtype

.proc extern @cal (%p: byval(@A)) : i32, cc "c"

.proc @f () : i32
entry:
    %b = alloca @B
    %r = call @cal(%b: byval(@B))
    ret %r
.endproc
