# Test 13: C FFI (importc, exportc, cdecl), pointers, addr, cast, sizeof,
# and manual alloc0/dealloc.

proc c_strlen(s: cstring): csize_t {.importc: "strlen", header: "<string.h>".}
proc c_abs(x: cint): cint {.importc: "abs", header: "<stdlib.h>".}

proc exportedMul(a, b: int64): int64 {.exportc: "nim_test_exported_mul", cdecl.} =
  a * b + 1

echo "c_strlen=", int(c_strlen("hello world"))
echo "c_abs=", int(c_abs(-1234))
echo "exported=", exportedMul(6, 7)

# addr, ptr dereference, mutation
var v: int = 42
let p: ptr int = addr v
p[] = p[] + 58
echo "ptr_val=", v, ",", p[]

# sizeof & cast
echo "sizeof=", sizeof(int8), ",", sizeof(int16), ",", sizeof(int32), ",", sizeof(int64)
let negOne: int32 = -1'i32
let asU32: uint32 = cast[uint32](negOne)
echo "cast_u32=", asU32

# Manual heap allocation via alloc0 / dealloc
let buf = cast[ptr UncheckedArray[int32]](alloc0(4 * sizeof(int32)))
buf[0] = 11
buf[1] = 22
buf[2] = 33
buf[3] = 44
echo "heap=", buf[0] + buf[1] + buf[2] + buf[3]
dealloc(buf)
