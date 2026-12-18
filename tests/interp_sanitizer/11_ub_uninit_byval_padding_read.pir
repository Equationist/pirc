; MODE: HIR
; EXPECT_SANITIZER_ERR: uninitialized
; Regression: uninitialized bytes in an inactive union payload must stay
; tracked across C ABI register-packed byval calls and still trap as UB if
; actually consumed by the callee.
.target "x86_64-unknown-linux-gnu"

.type @Payload, union
    .field i64
    .field f64
.endtype

.type @Tagged16, struct
    .field i32
    .field @Payload
.endtype

.proc @read_inactive_payload (%u: byval(@Tagged16)) : i32, cc "c", nounwind
entry:
    %pay = field_ptr @Tagged16, %u, 1
    %ip = field_ptr @Payload, %pay, 0
    %v = load.i64 %ip, align 8
    %v2 = add.i64 %v, 1
    %res = trunc.i32 %v2
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %u = alloca @Tagged16
    %tp = field_ptr @Tagged16, %u, 0
    store.i32 0, %tp, align 4
    %r = call @read_inactive_payload(%u)
    ret %r
.endproc
