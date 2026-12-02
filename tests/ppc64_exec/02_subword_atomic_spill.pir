target "powerpc64le-unknown-elf"

type @Bytes4 = [4 x i8]
@g_bytes = global @Bytes4 = { 10, 20, 30, 40 }, align 4

func @keep(%x: i64) -> i64 cc "c" nounwind { .entry: ret %x }
func @keep8(%x: i8) -> i8 cc "c" nounwind { .entry: ret %x }
func @keep32(%x: i32) -> i32 cc "c" nounwind { .entry: ret %x }
func @keepp(%x: ptr) -> ptr cc "c" nounwind { .entry: ret %x }

func @heavy_atomic(%p: ptr) -> i64 cc "c" nounwind {
.entry:
    %a0 = call @keep(1)
    %a1 = call @keep(2)
    %a2 = call @keep(3)
    %a3 = call @keep(4)
    %a4 = call @keep(5)
    %a5 = call @keep(6)
    %a6 = call @keep(7)
    %a7 = call @keep(8)
    %a8 = call @keep(9)
    %a9 = call @keep(10)
    %b0 = call @keep(11)
    %b1 = call @keep(12)
    %b2 = call @keep(13)
    %b3 = call @keep(14)
    %b4 = call @keep(15)
    %b5 = call @keep(16)
    %b6 = call @keep(17)
    %b7 = call @keep(18)
    %b8 = call @keep(19)
    %b9 = call @keep(20)
    %p1_0 = ptr_add.i64 %p, 1
    %p1   = call @keepp(%p1_0)
    %v    = call @keep8(5)
    %exp  = call @keep8(25)
    %des  = call @keep8(77)
    %z    = call @keep(0)
    jmp .lp(%z, 0)

.lp(%i: i64, %acc: i64):
    %done = cmp_ge_s.i64 %i, 3
    br %done, .after, .body

.body:
    %s0 = add.i64 %a0, %a1 [wrap]
    %s1 = add.i64 %a2, %a3 [wrap]
    %s2 = add.i64 %a4, %a5 [wrap]
    %s3 = add.i64 %a6, %a7 [wrap]
    %s4 = add.i64 %a8, %a9 [wrap]
    %s5 = add.i64 %b0, %b1 [wrap]
    %s6 = add.i64 %b2, %b3 [wrap]
    %s7 = add.i64 %b4, %b5 [wrap]
    %s8 = add.i64 %b6, %b7 [wrap]
    %s9 = add.i64 %b8, %b9 [wrap]
    %u0 = add.i64 %s0, %s1 [wrap]
    %u1 = add.i64 %s2, %s3 [wrap]
    %u2 = add.i64 %s4, %s5 [wrap]
    %u3 = add.i64 %s6, %s7 [wrap]
    %u4 = add.i64 %s8, %s9 [wrap]
    %v0 = add.i64 %u0, %u1 [wrap]
    %v1 = add.i64 %u2, %u3 [wrap]
    %v2 = add.i64 %v0, %v1 [wrap]
    %v3 = add.i64 %v2, %u4 [wrap]
    %nacc = add.i64 %acc, %v3 [wrap]
    %ni = add.i64 %i, 1 [wrap]
    jmp .lp(%ni, %nacc)

.after:
    %old = atomic_rmw.add.i8 %p1, %v [seq_cst]
    %c_old, %c_ok = atomic_cmpxchg.i8 %p1, %exp, %des [seq_cst, seq_cst]
    %oz = zext.i64 %old
    %coz = zext.i64 %c_old
    %cokz = zext.i64 %c_ok
    %r1 = add.i64 %acc, %oz [wrap]
    %r2 = add.i64 %r1, %coz [wrap]
    %r3 = add.i64 %r2, %cokz [wrap]
    ret %r3
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %p = addr @g_bytes
    %r = call @heavy_atomic(%p)
    %ok = cmp_eq.i64 %r, 676
    br %ok, .chk, .f1
.f1: ret 1

.chk:
    %p1 = ptr_add.i64 %p, 1
    %b1 = load.i8 %p1, align 1
    %ok2 = cmp_eq.i8 %b1, 77
    br %ok2, .chk3, .f2
.f2: ret 2

.chk3:
    %m1 = call @keep32(-1)
    %ip = inttoptr.ptr %m1
    %iu = ptrtoint.i64 %ip
    %ok3 = cmp_eq.i64 %iu, 4294967295
    br %ok3, .chk4, .f3
.f3: ret 3

.chk4:
    %k1 = const.i32 -1
    %ip2 = inttoptr.ptr %k1
    %iu2 = ptrtoint.i64 %ip2
    %ok4 = cmp_eq.i64 %iu2, 4294967295
    br %ok4, .pass, .f4
.f4: ret 4

.pass:
    ret 0
}
