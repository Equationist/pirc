; WASI smoke test 2: built-in bump allocator (malloc, calloc, realloc, free,
; __pir_os_alloc/calloc/realloc/free, growing memory beyond 64 KiB), bulk memory
; (memcpy, memmove overlap, memset, memcmp), string ops (strlen, strcmp, strncmp,
; strcpy), and WASI clocks (__pir_os_clock_mono_ns, __pir_os_clock_wall_ns).
; EXPECT_RC: 0
; EXPECT_OUT: WASI_HEAP_MEM_OK\n
.target "wasm32-unknown-wasi"

.rodata @s_abc, align 1
    .bytes "abcdef", 0
.enddata

.rodata @s_abx, align 1
    .bytes "abcxyz", 0
.enddata

.rodata @s_ok, align 1
    .bytes "WASI_HEAP_MEM_OK", 0
.enddata

.proc extern @malloc (%sz: i64) : ptr, cc "c"
.proc extern @calloc (%n: i64, %sz: i64) : ptr, cc "c"
.proc extern @realloc (%p: ptr, %sz: i64) : ptr, cc "c"
.proc extern @free (%p: ptr) : void, cc "c"
.proc extern @__pir_os_alloc (%sz: i64) : ptr, cc "c"
.proc extern @__pir_os_calloc (%n: i64, %sz: i64) : ptr, cc "c"
.proc extern @__pir_os_realloc (%p: ptr, %sz: i64) : ptr, cc "c"
.proc extern @__pir_os_free (%p: ptr) : void, cc "c"
.proc extern @memcpy (%d: ptr, %s: ptr, %n: i64) : ptr, cc "c"
.proc extern @memmove (%d: ptr, %s: ptr, %n: i64) : ptr, cc "c"
.proc extern @memset (%d: ptr, %c: i32, %n: i64) : ptr, cc "c"
.proc extern @memcmp (%a: ptr, %b: ptr, %n: i64) : i32, cc "c"
.proc extern @strlen (%s: ptr) : i64, cc "c"
.proc extern @strcmp (%a: ptr, %b: ptr) : i32, cc "c"
.proc extern @strncmp (%a: ptr, %b: ptr, %n: i64) : i32, cc "c"
.proc extern @strcpy (%d: ptr, %s: ptr) : ptr, cc "c"
.proc extern @__pir_os_clock_mono_ns () : i64, cc "c"
.proc extern @__pir_os_clock_wall_ns () : i64, cc "c"
.proc extern @puts (%s: ptr) : i32, cc "c"

.proc export @main () : i32, cc "c", nounwind
entry:
    ; 1. calloc zero-init + realloc preservation + growth past 100 KiB
    %p1 = call @calloc(16, 4)
    %z0 = load.i32 %p1, align 4
    %ok_z = cmp_eq.i32 %z0, 0
    br %ok_z, s2, fail

s2:
    store.i32 123456, %p1, align 4
    %p1_next = ptr_add.i32 %p1, 60
    store.i32 654321, %p1_next, align 4
    %p2 = call @realloc(%p1, 131072)
    %v0 = load.i32 %p2, align 4
    %p2_next = ptr_add.i32 %p2, 60
    %v1 = load.i32 %p2_next, align 4
    %ok_r0 = cmp_eq.i32 %v0, 123456
    %ok_r1 = cmp_eq.i32 %v1, 654321
    %ok_r = and.i8 %ok_r0, %ok_r1
    br %ok_r, s3, fail

s3:
    ; 2. PAL allocator aliases + free no-op
    %pa = call @__pir_os_alloc(64)
    %pb = call @__pir_os_calloc(8, 8)
    %pc = call @__pir_os_realloc(%pb, 128)
    call @__pir_os_free(%pa)
    call @__pir_os_free(%pc)
    call @free(%p2)

    ; 3. memset, memcpy, overlapping memmove, memcmp
    %buf = call @malloc(32)
    call @memset(%buf, 65, 16) ; 16 'A's
    %s1 = addr @s_abc
    call @strcpy(%buf, %s1) ; "abcdef\0"
    %len = call @strlen(%buf)
    %ok_len = cmp_eq.i64 %len, 6
    br %ok_len, s4, fail

s4:
    %s2p = addr @s_abx
    %c_eq = call @strcmp(%buf, %s1)
    %c_lt = call @strcmp(%buf, %s2p)
    %c_n3 = call @strncmp(%buf, %s2p, 3)
    %ok_c1 = cmp_eq.i32 %c_eq, 0
    %ok_c2 = cmp_lt_s.i32 %c_lt, 0
    %ok_c3 = cmp_eq.i32 %c_n3, 0
    %ok_ca = and.i8 %ok_c1, %ok_c2
    %ok_cb = and.i8 %ok_ca, %ok_c3
    br %ok_cb, s5, fail

s5:
    ; Overlapping memmove: shift "abcdef" right by 2 -> "ababcdef"
    %dst_ov = ptr_add.i32 %buf, 2
    call @memmove(%dst_ov, %buf, 6)
    %mc1 = call @memcmp(%dst_ov, %s1, 6)
    %ok_mm = cmp_eq.i32 %mc1, 0
    br %ok_mm, s6, fail

s6:
    ; Non-overlapping memcpy check
    %buf2 = call @malloc(16)
    call @memcpy(%buf2, %s1, 7)
    %mc2 = call @memcmp(%buf2, %s1, 7)
    %ok_mc = cmp_eq.i32 %mc2, 0
    br %ok_mc, s7, fail

s7:
    ; Clocks: wall > 0 and mono >= 0
    %t_wall = call @__pir_os_clock_wall_ns()
    %t_mono = call @__pir_os_clock_mono_ns()
    %ok_w = cmp_gt_s.i64 %t_wall, 0
    %ok_m = cmp_ge_s.i64 %t_mono, 0
    %ok_t = and.i8 %ok_w, %ok_m
    br %ok_t, ok, fail

ok:
    %ok_str = addr @s_ok
    call @puts(%ok_str)
    ret 0
fail:
    ret 1
.endproc
