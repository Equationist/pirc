; Regression C1: Direct object emission layout, relocations, sections, weak & raw symbols, aliases.
; Exercises:
;  - Mach-O LC_SEGMENT_64 align > 16 (align 64) and zerofill (__thread_bss) ordering
;  - Mach-O MH_SUBSECTIONS_VIA_SYMBOLS same-section rel32 SUBTRACTOR+UNSIGNED
;  - ELF .data.rel.ro for reloc-bearing rodata, prioritized .init_array.101, .data dedup
;  - COFF weak definitions, weak externs, and cross-section rel32
;  - PIR_RAW_SYM_PREFIX ('\x01') stripping on @raw"..." symbols
;  - Function alias STO_PPC64_LOCAL_8 (elf_other) propagation on PPC64 ELFv2
.target "aarch64-apple-darwin"

.sig @FnI32 (i32) : i32, cc "c"

.data @g_align64, align 64
    .i32 11
    .zero 60
.enddata
.tls @t_zero, i64, align 8
    .zero
.enddata
.tls @t_init, i64, align 8
    .i64 7
.enddata
.data @g_custom_data, section ".data", align 4
    .i32 13
.enddata
.rodata @ro_ptrs, align 8
    .ptr @g_align64
.enddata
.data @rel_same_sec, align 4
    .i32 3
    .rel32 @g_align64 - @rel_same_sec
.enddata
.rodata @ro_rel_fn, align 4
    .rel32 @helper_fn - @ro_rel_fn
.enddata
.rodata @init_prio, section ".init_array.101", align 8
    .ptr @ctor_nop
.enddata

.alias @helper_alias, @helper_fn

.proc weak extern @audit_c1_missing_weak () : void, cc "c", nounwind

.proc @ctor_nop () : void, cc "c", nounwind
entry:
    ret
.endproc

.proc @helper_fn (%x: i32) : i32, cc "c", nounwind, noinline
entry:
    %r = add.i32 %x, 5
    ret %r
.endproc

.proc weak @weak_add (%x: i32) : i32, cc "c", nounwind, noinline
entry:
    %r = add.i32 %x, 2
    ret %r
.endproc

.proc export @raw"audit_c1_raw_fn" (%x: i32) : i32, cc "c", nounwind, noinline
entry:
    %r = add.i32 %x, 4
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %rp = addr @ro_ptrs
    %ap = load.ptr %rp, align 8
    %a0 = load.i32 %ap, align 4
    %cp = addr @g_custom_data
    %c0 = load.i32 %cp, align 4
    %tzp = addr @t_zero
    %tz0 = load.i64 %tzp, align 8
    %tz1 = add.i64 %tz0, 3
    store.i64 %tz1, %tzp, align 8
    %tz2 = load.i64 %tzp, align 8
    %tip = addr @t_init
    %ti0 = load.i64 %tip, align 8
    %rbp = addr @rel_same_sec
    %dp = ptr_add.i64 %rbp, 4
    %d32 = load.i32 %dp, align 4
    %d64 = sext.i64 %d32
    %ai = ptrtoint.i64 %ap
    %ri = ptrtoint.i64 %rbp
    %diff = sub.i64 %ai, %ri
    %dok = cmp_eq.i64 %d64, %diff
    %rv0 = zext.i32 %dok
    %h0 = call @helper_alias : @FnI32(1)
    %w0 = call @weak_add(1)
    %r0 = call @raw"audit_c1_raw_fn"(1)
    %rfp = addr @ro_rel_fn
    %rfv = load.i32 %rfp, align 4
    %rf64 = sext.i64 %rfv
    %hfp = addr @helper_fn
    %hfi = ptrtoint.i64 %hfp
    %rfi = ptrtoint.i64 %rfp
    %fdiff = sub.i64 %hfi, %rfi
    %fok = cmp_eq.i64 %rf64, %fdiff
    %rfz = zext.i32 %fok
    %tz32 = trunc.i32 %tz2
    %ti32 = trunc.i32 %ti0
    %s1 = add.i32 %a0, %c0
    %s2 = add.i32 %s1, %tz32
    %s3 = add.i32 %s2, %ti32
    %s4 = add.i32 %s3, %rv0
    %s5 = add.i32 %s4, %h0
    %s6 = add.i32 %s5, %w0
    %s7 = add.i32 %s6, %r0
    %s8 = add.i32 %s7, %rfz
    ret %s8
.endproc
