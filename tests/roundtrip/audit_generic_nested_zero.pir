; Regression (Audit Bug G4): explicit-size .zero N on a sub-field of a nested
; aggregate under .target "generic" must not consume the whole inner struct.
.target "generic"

.type @S, struct
    .field i32
    .field i32
.endtype

.type @Outer, struct
    .field @S
    .field i32
.endtype

.type @PaddedInner, struct
    .field i8
    .field i32
.endtype

.type @PaddedOuter, struct
    .field @PaddedInner
    .field i8
.endtype

.data @g_padded, @PaddedOuter, align 4
    .zero 8
    .i8 7
.enddata

.data @g_outer, @Outer, align 4
    .zero 4
    .i32 7
    .i32 9
.enddata

.proc export @read_outer () : i32, nounwind
entry:
    %p = addr @g_outer
    %ps = field_ptr @Outer, %p, 0
    %pf1 = field_ptr @S, %ps, 1
    %pf2 = field_ptr @Outer, %p, 1
    %v1 = load.i32 %pf1, align 4
    %v2 = load.i32 %pf2, align 4
    %sum = add.i32 %v1, %v2
    ret %sum
.endproc
