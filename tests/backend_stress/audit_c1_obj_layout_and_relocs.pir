// Regression C1: Direct object emission layout, relocations, sections, weak & raw symbols, aliases.
// Exercises:
//  - Mach-O LC_SEGMENT_64 align > 16 (align 64) and zerofill (__thread_bss) ordering
//  - Mach-O MH_SUBSECTIONS_VIA_SYMBOLS same-section rel32 SUBTRACTOR+UNSIGNED
//  - ELF .data.rel.ro for reloc-bearing rodata, prioritized .init_array.101, .data dedup
//  - COFF weak definitions, weak externs, and cross-section rel32
//  - PIR_RAW_SYM_PREFIX ('\x01') stripping on @raw"..." symbols
//  - Function alias STO_PPC64_LOCAL_8 (elf_other) propagation on PPC64 ELFv2
target "aarch64-apple-darwin"

sig @FnI32 = (i32) -> i32 cc "c"

@g_align64     = global align 64 { i32 11, zeroinit 60 }
@t_zero        = tls i64 = zeroinit, align 8
@t_init        = tls i64 = 7, align 8
@g_custom_data = global section ".data" align 4 { i32 13 }
@ro_ptrs       = data align 8 { ptr @g_align64 }
@rel_same_sec  = global align 4 { i32 3, rel32 @g_align64 - @rel_same_sec }
@ro_rel_fn     = data align 4 { rel32 @helper_fn - @ro_rel_fn }
@init_prio     = data section ".init_array.101" align 8 { ptr @ctor_nop }

@helper_alias  = alias @helper_fn

weak extern func @audit_c1_missing_weak() -> void cc "c" nounwind

func @ctor_nop() -> void cc "c" nounwind {
.entry:
    ret
}

func @helper_fn(%x: i32) -> i32 cc "c" nounwind noinline {
.entry:
    %r = add.i32 %x, 5 [wrap]
    ret %r
}

weak func @weak_add(%x: i32) -> i32 cc "c" nounwind noinline {
.entry:
    %r = add.i32 %x, 2 [wrap]
    ret %r
}

export func @raw"audit_c1_raw_fn"(%x: i32) -> i32 cc "c" nounwind noinline {
.entry:
    %r = add.i32 %x, 4 [wrap]
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // Verify align-64 global and reloc-bearing rodata pointer
    %rp = addr @ro_ptrs
    %ap = load.ptr %rp, align 8
    %a0 = load.i32 %ap, align 4

    // Verify custom ".data" deduplicated global
    %cp = addr @g_custom_data
    %c0 = load.i32 %cp, align 4

    // Verify zero-init and initialized TLS variables
    %tzp = addr @t_zero
    %tz0 = load.i64 %tzp, align 8
    %tz1 = add.i64 %tz0, 3 [wrap]
    store.i64 %tz1, %tzp, align 8
    %tz2 = load.i64 %tzp, align 8
    %tip = addr @t_init
    %ti0 = load.i64 %tip, align 8

    // Verify same-section rel32 delta equals exact address difference (@g_align64 - @rel_same_sec)
    %rbp  = addr @rel_same_sec
    %dp   = ptr_add.i64 %rbp, 4
    %d32  = load.i32 %dp, align 4
    %d64  = sext.i64 %d32
    %ai   = ptrtoint.i64 %ap
    %ri   = ptrtoint.i64 %rbp
    %diff = sub.i64 %ai, %ri [wrap]
    %dok  = cmp_eq.i64 %d64, %diff
    %rv0  = zext.i32 %dok

    // Verify function alias, weak def, and raw symbol
    %h0  = call @helper_alias : @FnI32(1)
    %w0  = call @weak_add(1)
    %r0  = call @raw"audit_c1_raw_fn"(1)

    // Verify cross-section rel32 delta equals exact address difference (@helper_fn - @ro_rel_fn)
    %rfp   = addr @ro_rel_fn
    %rfv   = load.i32 %rfp, align 4
    %rf64  = sext.i64 %rfv
    %hfp   = addr @helper_fn
    %hfi   = ptrtoint.i64 %hfp
    %rfi   = ptrtoint.i64 %rfp
    %fdiff = sub.i64 %hfi, %rfi [wrap]
    %fok   = cmp_eq.i64 %rf64, %fdiff
    %rfz   = zext.i32 %fok

    // Expected: a0(11) + c0(13) + tz2(3) + ti0(7) + rv0(1) + h0(6) + w0(3) + r0(5) + rfz(1) = 50
    %tz32 = trunc.i32 %tz2
    %ti32 = trunc.i32 %ti0
    %s1 = add.i32 %a0, %c0 [wrap]
    %s2 = add.i32 %s1, %tz32 [wrap]
    %s3 = add.i32 %s2, %ti32 [wrap]
    %s4 = add.i32 %s3, %rv0 [wrap]
    %s5 = add.i32 %s4, %h0 [wrap]
    %s6 = add.i32 %s5, %w0 [wrap]
    %s7 = add.i32 %s6, %r0 [wrap]
    %s8 = add.i32 %s7, %rfz [wrap]
    ret %s8
}
