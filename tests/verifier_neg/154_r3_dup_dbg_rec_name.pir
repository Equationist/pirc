// Regression (R3 Bug 3): Duplicate debug record names must be rejected.
file 0 "dup.c"
!cu0 = dbg_cu { producer: "pirc", lang: "c99", dir: ".", opt: 0 }
!cu0 = dbg_cu { producer: "pirc", lang: "c99", dir: ".", opt: 0 }

func @f() -> void {
.entry:
    ret
}
