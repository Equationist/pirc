# Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
# Cross-platform portability probe for Nim (nim-pir).
# Returns 42 on full pass, or 1..8 identifying the failing sub-check.

type
  Rec = object
    tag: int8
    val: int32
    half: int16
    flag: uint8
    tail: int32

  Item = object
    k: int32
    c: int8

  Pair = object
    a: int32
    b: int32
    tag: int8

var g_tab: array[4, int32] = [11'i32, -22'i32, 33'i32, -44'i32]
var g_acc: int32 = 100'i32

proc mutateRec(p: var Rec) =
  if p.tag != -17'i8 or p.val != 1193046'i32 or p.half != -321'i16 or
     p.flag != 99'u8 or p.tail != -77777'i32:
    p.val = -1'i32
    return
  p.tag = 23'i8
  p.val += 1000'i32
  p.half = 456'i16
  p.flag = 7'u8
  p.tail -= 223'i32

proc sumItems(arr: var array[4, Item]): int32 =
  var total: int32 = 0'i32
  for i in 0'i32 .. 3'i32:
    total += arr[i].k + int32(arr[i].c)
  return total

proc sum10(a0: int8, a1: int32, a2: int16, a3: int32, a4: int8,
           a5: int32, a6: int16, a7: int32, a8: int8, a9: int32): int32 =
  result = int32(a0) * 1'i32 + a1 * 2'i32 + int32(a2) * 3'i32 + a3 * 4'i32 +
           int32(a4) * 5'i32 + a5 * 6'i32 + int32(a6) * 7'i32 + a7 * 8'i32 +
           int32(a8) * 9'i32 + a9 * 10'i32

proc transformPair(pIn: Pair): Pair =
  var p = pIn
  result = Pair(a: p.a + 10'i32, b: p.b - 5'i32, tag: p.tag + 1'i8)
  p.a = 999'i32
  p.b = -999'i32
  p.tag = 99'i8

proc recMix(n: int32, x: int32): int32 =
  if n <= 0'i32:
    return x
  let a = x + n * 3'i32
  let b = x - n * 2'i32
  let c = sum10(1'i8, -2'i32, 3'i16, -4'i32, 5'i8, -6'i32, 7'i16, -8'i32, 9'i8, -10'i32)
  let sub = recMix(n - 1'i32, x + 1'i32)
  return sub + a * 2'i32 - b + (c + 55'i32)

proc bumpGlobal(idx: int32, delta: int32) =
  g_acc += g_tab[idx] + delta
  g_tab[idx] += 1'i32

proc dispatch(k: int32): int32 =
  case k
  of 0'i32: result = 3'i32
  of 1'i32: result = 7'i32
  of 2'i32: result = -5'i32
  of 5'i32: result = 19'i32
  of 10'i32: result = 31'i32
  else: result = k * 2'i32

proc checkWidening(sb: int8, ub: uint8, sh: int16, uh: uint16,
                   nv: int32, dv: int32, uv: uint32): int32 =
  if int32(sb) + int32(ub) != 245'i32: return 0'i32
  if int32(sh) + int32(uh) != 39700'i32: return 0'i32
  if (nv div dv) != -3'i32 or (nv mod dv) != -2'i32: return 0'i32
  if ((uv shr 8'u32) and 0xFF'u32) != 0x56'u32: return 0'i32
  return 1'i32

proc port_test(): int32 {.exportc.} =
  var r = Rec(tag: -17'i8, val: 1193046'i32, half: -321'i16, flag: 99'u8, tail: -77777'i32)
  mutateRec(r)
  if r.tag != 23'i8 or r.val != 1194046'i32 or r.half != 456'i16 or
     r.flag != 7'u8 or r.tail != -78000'i32:
    return 1'i32

  var items: array[4, Item]
  for i in 0'i32 .. 3'i32:
    items[i].k = (i + 1'i32) * 1000'i32
    items[i].c = int8((i + 1'i32) * 10'i32)
  if sumItems(items) != 10100'i32:
    return 2'i32

  if sum10(1'i8, -2'i32, 3'i16, -4'i32, 5'i8, -6'i32, 7'i16, -8'i32, 9'i8, -10'i32) != -55'i32:
    return 3'i32

  let p = Pair(a: 100'i32, b: -30'i32, tag: 5'i8)
  let q = transformPair(p)
  if q.a != 110'i32 or q.b != -35'i32 or q.tag != 6'i8 or
     p.a != 100'i32 or p.b != -30'i32 or p.tag != 5'i8:
    return 4'i32

  if recMix(5'i32, 10'i32) != 195'i32:
    return 5'i32

  if checkWidening(-5'i8, 250'u8, -300'i16, 40000'u16, -17'i32, 5'i32, 0x12345678'u32) == 0'i32:
    return 6'i32

  bumpGlobal(0'i32, 5'i32)
  bumpGlobal(1'i32, 10'i32)
  bumpGlobal(3'i32, 44'i32)
  if g_acc != 104'i32 or g_tab[0] + g_tab[1] + g_tab[2] + g_tab[3] != -19'i32:
    return 7'i32

  var sw: int32 = 0'i32
  for k in 0'i32 .. 10'i32:
    sw += dispatch(k)
  if sw != 129'i32:
    return 8'i32

  return 42'i32
