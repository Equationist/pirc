; MODE: HIR
; EXPECT_RET: 42
; Regression test for extended PAL v1.0.0 procedures under pirc --interp:
; - __pir_os_getpid, __pir_os_temp_dir, __pir_os_mkdtemp, __pir_os_rmdir
; - __pir_os_path_stat, __pir_os_path_access, __pir_os_realpath
; - __pir_os_dir_open / __pir_os_dir_next / __pir_os_dir_close
; - __pir_os_setenv / __pir_os_getenv / __pir_os_unsetenv
; - __pir_os_local_time_fields, __pir_os_random_bytes, __pir_os_shell

.target "x86_64-unknown-linux-gnu"

.rodata @s_prefix, align 1
    .bytes "pir_pal_interp\0"
.enddata

.rodata @s_env_k, align 1
    .bytes "PIR_PAL_INTERP_TEST_KEY\0"
.enddata

.rodata @s_env_v, align 1
    .bytes "hello_pal\0"
.enddata

.rodata @s_sh_ok, align 1
    .bytes "true\0"
.enddata

.rodata @s_sh_rc, align 1
    .bytes "exit 7\0"
.enddata

.proc extern @__pir_os_getpid () : i32, cc "c"
.proc extern @__pir_os_temp_dir (%out: ptr, %cap: i64) : i64, cc "c"
.proc extern @__pir_os_mkdtemp (%prefix: ptr, %out: ptr, %cap: i64) : i32, cc "c"
.proc extern @__pir_os_rmdir (%path: ptr) : i32, cc "c"
.proc extern @__pir_os_path_stat (%path: ptr, %follow: i32, %kind: ptr, %mode: ptr, %size: ptr, %mtime: ptr) : i32, cc "c"
.proc extern @__pir_os_path_access (%path: ptr, %mask: i32) : i32, cc "c"
.proc extern @__pir_os_realpath (%path: ptr, %out: ptr, %cap: i64) : i64, cc "c"
.proc extern @__pir_os_dir_open (%path: ptr) : ptr, cc "c"
.proc extern @__pir_os_dir_next (%dir: ptr, %out: ptr, %cap: i64, %kind: ptr) : i64, cc "c"
.proc extern @__pir_os_dir_close (%dir: ptr) : i32, cc "c"
.proc extern @__pir_os_setenv (%name: ptr, %val: ptr, %overwrite: i32) : i32, cc "c"
.proc extern @__pir_os_getenv (%name: ptr, %out: ptr, %cap: i64) : i64, cc "c"
.proc extern @__pir_os_unsetenv (%name: ptr) : i32, cc "c"
.proc extern @__pir_os_local_time_fields (%wall_ns: i64, %out8: ptr) : i32, cc "c"
.proc extern @__pir_os_random_bytes (%buf: ptr, %len: i64) : i32, cc "c"
.proc extern @__pir_os_shell (%cmd: ptr) : i32, cc "c"

.proc export @main () : i32, cc "c", nounwind
entry:
    %tbuf   = alloca.ptr 512, align 1
    %dbuf   = alloca.ptr 512, align 1
    %rbuf   = alloca.ptr 512, align 1
    %ebuf   = alloca.ptr 64, align 1
    %nbuf   = alloca.ptr 256, align 1
    %rand   = alloca.ptr 16, align 1
    %t8     = alloca.ptr 32, align 4
    %kind   = alloca.ptr 4, align 4
    %mode   = alloca.ptr 4, align 4
    %sz     = alloca.ptr 8, align 8
    %mtime  = alloca.ptr 8, align 8

    ; 1. getpid > 0
    %pid = call @__pir_os_getpid()
    %ok_pid = cmp_gt_s.i32 %pid, 0
    br %ok_pid, check_tempdir, fail_pid

check_tempdir:
    ; 2. temp_dir > 0
    %tdlen = call @__pir_os_temp_dir(%tbuf, 512)
    %ok_td = cmp_gt_s.i64 %tdlen, 0
    br %ok_td, check_mkdtemp, fail_td

check_mkdtemp:
    ; 3. mkdtemp + path_stat (PIR_FILE_DIR == 2) + path_access + realpath + dir_open/next/close + rmdir
    %pfx = addr @s_prefix
    %dlen = call @__pir_os_mkdtemp(%pfx, %dbuf, 512)
    %ok_mkd = cmp_eq.i32 %dlen, 0
    br %ok_mkd, check_stat, fail_mkd

check_stat:
    %st_rc = call @__pir_os_path_stat(%dbuf, 1, %kind, %mode, %sz, %mtime)
    %ok_st0 = cmp_eq.i32 %st_rc, 0
    %kv = load.i32 %kind, align 4
    %ok_dir = cmp_eq.i32 %kv, 2
    %acc_rc = call @__pir_os_path_access(%dbuf, 0)
    %ok_acc = cmp_eq.i32 %acc_rc, 0
    %rp_len = call @__pir_os_realpath(%dbuf, %rbuf, 512)
    %ok_rp = cmp_gt_s.i64 %rp_len, 0
    %a1 = and.i8 %ok_st0, %ok_dir
    %a2 = and.i8 %ok_acc, %ok_rp
    %a3 = and.i8 %a1, %a2
    br %a3, check_dir_iter, cleanup_fail

check_dir_iter:
    %dh = call @__pir_os_dir_open(%dbuf)
    %ok_dh = cmp_ne.ptr %dh, null
    br %ok_dh, do_dir_next, cleanup_fail

do_dir_next:
    ; Empty temp dir => dir_next returns 0 (EOF)
    %dn = call @__pir_os_dir_next(%dh, %nbuf, 256, %kind)
    %dc = call @__pir_os_dir_close(%dh)
    %rm = call @__pir_os_rmdir(%dbuf)
    %ok_dn = cmp_eq.i64 %dn, 0
    %ok_dc = cmp_eq.i32 %dc, 0
    %ok_rm = cmp_eq.i32 %rm, 0
    %d1 = and.i8 %ok_dn, %ok_dc
    %d2 = and.i8 %d1, %ok_rm
    br %d2, check_env, fail_dir

check_env:
    %ek = addr @s_env_k
    %ev = addr @s_env_v
    %se = call @__pir_os_setenv(%ek, %ev, 1)
    %ge = call @__pir_os_getenv(%ek, %ebuf, 64)
    %ue = call @__pir_os_unsetenv(%ek)
    %ge2 = call @__pir_os_getenv(%ek, %ebuf, 64)
    %ok_se = cmp_eq.i32 %se, 0
    %ok_ge = cmp_eq.i64 %ge, 9
    %ok_ue = cmp_eq.i32 %ue, 0
    %ok_ge2 = cmp_eq.i64 %ge2, -2
    %e1 = and.i8 %ok_se, %ok_ge
    %e2 = and.i8 %ok_ue, %ok_ge2
    %e3 = and.i8 %e1, %e2
    br %e3, check_time_rand, fail_env

check_time_rand:
    ; 2026-06-15T12:00:00Z = 1781524800_000000000 ns
    %trc = call @__pir_os_local_time_fields(1781524800000000000, %t8)
    %yr = load.i32 %t8, align 4
    %ok_trc = cmp_eq.i32 %trc, 0
    %ok_yr = cmp_eq.i32 %yr, 2026
    %rrc = call @__pir_os_random_bytes(%rand, 16)
    %ok_rrc = cmp_eq.i32 %rrc, 0
    %t1 = and.i8 %ok_trc, %ok_yr
    %t2 = and.i8 %t1, %ok_rrc
    br %t2, check_shell, fail_time

check_shell:
    %sh1 = addr @s_sh_ok
    %sh2 = addr @s_sh_rc
    %rc1 = call @__pir_os_shell(%sh1)
    %rc2 = call @__pir_os_shell(%sh2)
    %ok_s1 = cmp_eq.i32 %rc1, 0
    %ok_s2 = cmp_eq.i32 %rc2, 7
    %ok_s = and.i8 %ok_s1, %ok_s2
    br %ok_s, ok_exit, fail_shell

cleanup_fail:
    %rm_err = call @__pir_os_rmdir(%dbuf)
    ret 2

ok_exit:
    ret 42

fail_pid:
    ret 11
fail_td:
    ret 12
fail_mkd:
    ret 13
fail_dir:
    ret 14
fail_env:
    ret 15
fail_time:
    ret 16
fail_shell:
    ret 17
.endproc
