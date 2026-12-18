# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

## Nim PType -> PIR type classification, memory layout, and runtime TypeInfo registry.

import std/[tables, sets, strutils]
import compiler/[ast, types, options, idents, int128]
import pir_writer

type
  ItemKey* = tuple[module, item: int32]
  PirTypeKind* = enum
    ptkVoid
    ptkBool
    ptkChar
    ptkSInt
    ptkUInt
    ptkFloat
    ptkPtr       # ptr T, ref T, cstring, pointer, nimcall/cdecl proc ptr
    ptkStr       # NimStr { len: i64, p: ptr } (16 bytes)
    ptkSeq       # NimSeq { len: i64, p: ptr } (16 bytes)
    ptkOpenArray # { data: ptr, len: i64 } (16 bytes)
    ptkClosure   # { fn: ptr, env: ptr } (16 bytes)
    ptkArray     # fixed-size array [N x elem]
    ptkObject    # Nim object (possibly inherited, possibly with m_type header, possibly variant)
    ptkTuple     # Nim tuple
    ptkSmallSet  # bitset <= 64 bits stored in i8/i16/i32/i64
    ptkLargeSet  # bitset > 64 bits stored in byte array

  PirFieldLayout* = object
    sym*: PSym
    name*: string
    offset*: int
    typ*: PType
    size*: int
    align*: int

  PirTypeLayout* = ref object
    kind*: PirTypeKind
    pirTy*: string      # scalar PIR type ("i8", "i64", "f64", "ptr", "void") or "ptr" for aggregates
    nimType*: PType     # skipped underlying Nim PType (for deep-copy / RTTI helpers)
    size*: int
    align*: int
    isAgg*: bool        # true => passed/stored by memory address in local slots
    isSigned*: bool
    isPacked*: bool
    hasTypeHeader*: bool
    elemType*: PType    # for array/seq/openArray/ptr/ref/set
    arrayLen*: int      # for ptkArray
    firstOrd*: int64    # for ptkArray / ptkSmallSet / ptkLargeSet
    fields*: seq[PirFieldLayout]
    fieldById*: Table[ItemKey, int]  # symKey -> index in fields
    fieldByName*: Table[string, int]

  TypeCache* = ref object
    w*: PirWriter
    conf*: ConfigRef
    layouts*: Table[ItemKey, PirTypeLayout]
    typeInfos*: Table[ItemKey, string]      # typeKey -> @__nti_...
    pirTypes*: Table[ItemKey, string]       # typeKey -> @__nty_...
    visitingPirTypes*: Table[ItemKey, bool]

proc alignUp*(v, a: int): int {.inline.} =
  if a <= 1: return v
  let r = v mod a
  if r == 0: v else: v + (a - r)

proc typeKey*(t: PType): ItemKey {.inline.} =
  if t == nil: return (0'i32, 0'i32)
  (t.itemId.module, t.itemId.item)

proc symKey*(s: PSym): ItemKey {.inline.} =
  if s == nil: return (0'i32, 0'i32)
  (s.itemId.module, s.itemId.item)

proc itemKeyStr*(k: ItemKey): string {.inline.} =
  let ms = if k.module < 0: "m" & $(-int64(k.module)) else: $k.module
  let isStr = if k.item < 0: "m" & $(-int64(k.item)) else: $k.item
  ms & "_" & isStr

proc newTypeCache*(w: PirWriter; conf: ConfigRef): TypeCache =
  TypeCache(
    w: w,
    conf: conf,
    layouts: initTable[ItemKey, PirTypeLayout](),
    typeInfos: initTable[ItemKey, string](),
    pirTypes: initTable[ItemKey, string](),
    visitingPirTypes: initTable[ItemKey, bool]()
  )

proc skipNimType*(t: PType): PType =
  result = t
  while result != nil and result.kind in {tyGenericInst, tyAlias, tySink, tyDistinct,
                                          tyRange, tyInferred, tyOwned}:
    if result.kind == tyDistinct and result.len > 0:
      result = result.elementType
    elif result.len > 0:
      result = result.last
    else:
      break

proc hasObjectTypeHeader*(t: PType): bool =
  let base = skipNimType(t)
  if base == nil or base.kind != tyObject: return false
  if tfInheritable in base.flags: return true
  if base.len > 0 and base.baseClass != nil: return true
  if base.sym != nil and base.sym.name.s in ["RootObj", "RootEffect", "Exception",
      "Defect", "CatchableError", "ValueError", "IOError", "OSError", "KeyError",
      "IndexDefect", "RangeDefect", "AssertionDefect", "DivByZeroDefect",
      "OverflowDefect", "NilAccessDefect", "ObjectConversionDefect"]:
    return true
  return false

proc getLayout*(tc: TypeCache; rawType: PType): PirTypeLayout

proc collectRecFields(tc: TypeCache; n: PNode; off: var int; maxAlign: var int;
                      fields: var seq[PirFieldLayout]; isPacked = false) =
  if n == nil: return
  case n.kind
  of nkRecList:
    for c in n:
      tc.collectRecFields(c, off, maxAlign, fields, isPacked)
  of nkSym:
    let s = n.sym
    let fl = tc.getLayout(s.typ)
    let fa = if isPacked: 1 else: max(1, fl.align)
    let fs = max(1, fl.size)
    off = alignUp(off, fa)
    if fa > maxAlign: maxAlign = fa
    fields.add(PirFieldLayout(
      sym: s,
      name: s.name.s,
      offset: off,
      typ: s.typ,
      size: fs,
      align: fa
    ))
    off += fs
  of nkRecCase:
    # Discriminant field first
    tc.collectRecFields(n[0], off, maxAlign, fields, isPacked)
    # Variant branches overlap starting at the same base offset
    let baseOff = off
    var branchMaxEnd = baseOff
    for i in 1..<n.len:
      let br = n[i]
      if br.kind in {nkOfBranch, nkElse} and br.len > 0:
        var brOff = baseOff
        tc.collectRecFields(br[^1], brOff, maxAlign, fields, isPacked)
        if brOff > branchMaxEnd: branchMaxEnd = brOff
    off = branchMaxEnd
  else:
    discard

proc getLayout*(tc: TypeCache; rawType: PType): PirTypeLayout =
  if rawType == nil:
    return PirTypeLayout(kind: ptkVoid, pirTy: "void", size: 0, align: 1)

  # Keep tyVar/tyLent before skipping tyDistinct/tyRange
  if rawType.kind in {tyVar, tyLent}:
    return PirTypeLayout(kind: ptkPtr, pirTy: "ptr", size: tc.w.ptrBytes, align: tc.w.ptrBytes,
                         elemType: if rawType.len > 0: rawType.elementType else: nil)

  let t = skipNimType(rawType)
  if t == nil:
    return PirTypeLayout(kind: ptkVoid, pirTy: "void", size: 0, align: 1)

  let k = typeKey(t)
  if k in tc.layouts:
    return tc.layouts[k]

  let ptrB = tc.w.ptrBytes
  let ptrInt = tc.w.ptrIntTy()

  var res = PirTypeLayout(kind: ptkVoid, pirTy: "void", size: 0, align: 1)
  case t.kind
  of tyEmpty, tyVoid, tyNone, tyTypeDesc, tyStatic, tyUntyped, tyTyped:
    res = PirTypeLayout(kind: ptkVoid, pirTy: "void", size: 0, align: 1)
  of tyBool:
    res = PirTypeLayout(kind: ptkBool, pirTy: "i8", size: 1, align: 1)
  of tyChar:
    res = PirTypeLayout(kind: ptkChar, pirTy: "i8", size: 1, align: 1)
  of tyInt8:
    res = PirTypeLayout(kind: ptkSInt, pirTy: "i8", size: 1, align: 1, isSigned: true)
  of tyInt16:
    res = PirTypeLayout(kind: ptkSInt, pirTy: "i16", size: 2, align: 2, isSigned: true)
  of tyInt32:
    res = PirTypeLayout(kind: ptkSInt, pirTy: "i32", size: 4, align: 4, isSigned: true)
  of tyInt64:
    res = PirTypeLayout(kind: ptkSInt, pirTy: "i64", size: 8, align: 8, isSigned: true)
  of tyInt:
    res = PirTypeLayout(kind: ptkSInt, pirTy: ptrInt, size: ptrB, align: ptrB, isSigned: true)
  of tyUInt8:
    res = PirTypeLayout(kind: ptkUInt, pirTy: "i8", size: 1, align: 1)
  of tyUInt16:
    res = PirTypeLayout(kind: ptkUInt, pirTy: "i16", size: 2, align: 2)
  of tyUInt32:
    res = PirTypeLayout(kind: ptkUInt, pirTy: "i32", size: 4, align: 4)
  of tyUInt64:
    res = PirTypeLayout(kind: ptkUInt, pirTy: "i64", size: 8, align: 8)
  of tyUInt:
    res = PirTypeLayout(kind: ptkUInt, pirTy: ptrInt, size: ptrB, align: ptrB)
  of tyEnum:
    let sz = int(getSize(tc.conf, t))
    let isNeg = toInt64(firstOrd(tc.conf, t)) < 0
    if sz <= 1:
      res = PirTypeLayout(kind: if isNeg: ptkSInt else: ptkUInt, pirTy: "i8", size: 1, align: 1, isSigned: isNeg)
    elif sz <= 2:
      res = PirTypeLayout(kind: if isNeg: ptkSInt else: ptkUInt, pirTy: "i16", size: 2, align: 2, isSigned: isNeg)
    elif sz <= 4:
      res = PirTypeLayout(kind: ptkSInt, pirTy: "i32", size: 4, align: 4, isSigned: true)
    else:
      res = PirTypeLayout(kind: ptkSInt, pirTy: "i64", size: 8, align: 8, isSigned: true)
  of tyFloat32:
    res = PirTypeLayout(kind: ptkFloat, pirTy: "f32", size: 4, align: 4, isSigned: true)
  of tyFloat, tyFloat64, tyFloat128:
    res = PirTypeLayout(kind: ptkFloat, pirTy: "f64", size: 8, align: 8, isSigned: true)
  of tyPointer, tyCstring, tyNil, tyPtr, tyRef:
    res = PirTypeLayout(
      kind: ptkPtr, pirTy: "ptr", size: ptrB, align: ptrB,
      elemType: if t.len > 0: t.last else: nil
    )
  of tyUncheckedArray:
    let elemT = if t.len > 0: t.elementType else: nil
    let el = tc.getLayout(elemT)
    res = PirTypeLayout(
      kind: ptkArray, pirTy: "ptr", size: max(1, el.size), align: max(1, el.align), isAgg: true,
      elemType: elemT, arrayLen: 0, firstOrd: 0
    )
  of tyProc:
    if t.callConv == ccClosure:
      res = PirTypeLayout(kind: ptkClosure, pirTy: "ptr", size: 16, align: 8, isAgg: true)
    else:
      res = PirTypeLayout(kind: ptkPtr, pirTy: "ptr", size: ptrB, align: ptrB)
  of tyString:
    res = PirTypeLayout(kind: ptkStr, pirTy: "ptr", size: 16, align: 8, isAgg: true)
  of tySequence:
    res = PirTypeLayout(
      kind: ptkSeq, pirTy: "ptr", size: 16, align: 8, isAgg: true,
      elemType: if t.len > 0: t.elementType else: nil
    )
  of tyOpenArray, tyVarargs:
    res = PirTypeLayout(
      kind: ptkOpenArray, pirTy: "ptr", size: 16, align: 8, isAgg: true,
      elemType: if t.len > 0: t.elementType else: nil
    )
  of tyArray:
    let elemT = if t.len >= 2: t.elementType else: nil
    let el = tc.getLayout(elemT)
    let lo = toInt64(firstOrd(tc.conf, t.indexType))
    let hi = toInt64(lastOrd(tc.conf, t.indexType))
    let cnt = max(0, int(hi - lo + 1))
    let total = max(1, cnt * max(1, el.size))
    res = PirTypeLayout(
      kind: ptkArray, pirTy: "ptr", size: total, align: max(1, el.align), isAgg: true,
      elemType: elemT, arrayLen: cnt, firstOrd: lo
    )
  of tySet:
    let elemT = if t.len > 0: t.elementType else: nil
    let lo = if elemT != nil: toInt64(firstOrd(tc.conf, elemT)) else: 0'i64
    let sz = max(1, int(getSize(tc.conf, t)))
    if sz <= 8:
      let pty = if sz <= 1: "i8" elif sz <= 2: "i16" elif sz <= 4: "i32" else: "i64"
      let rsz = if sz <= 1: 1 elif sz <= 2: 2 elif sz <= 4: 4 else: 8
      res = PirTypeLayout(
        kind: ptkSmallSet, pirTy: pty, size: rsz, align: rsz, isAgg: false,
        elemType: elemT, firstOrd: lo
      )
    else:
      res = PirTypeLayout(
        kind: ptkLargeSet, pirTy: "ptr", size: sz, align: 8, isAgg: true,
        elemType: elemT, firstOrd: lo
      )
  of tyTuple:
    res = PirTypeLayout(kind: ptkTuple, pirTy: "ptr", nimType: t, size: 1, align: 1, isAgg: true)
    tc.layouts[k] = res
    var off = 0
    var maxA = 1
    for i in 0..<t.len:
      let ft = t[i]
      let fl = tc.getLayout(ft)
      let fa = max(1, fl.align)
      let fs = max(1, fl.size)
      off = alignUp(off, fa)
      if fa > maxA: maxA = fa
      var fname = "Field" & $i
      var fsym: PSym = nil
      if t.n != nil and i < t.n.len and t.n[i].kind == nkSym:
        fsym = t.n[i].sym
        fname = fsym.name.s
      res.fields.add(PirFieldLayout(sym: fsym, name: fname, offset: off, typ: ft, size: fs, align: fa))
      off += fs
    res.size = max(1, alignUp(off, maxA))
    res.align = maxA
    for i, f in res.fields:
      if f.sym != nil: res.fieldById[symKey(f.sym)] = i
      res.fieldByName[f.name.toLowerAscii()] = i
    return res
  of tyObject:
    let isPacked = tfPacked in t.flags
    res = PirTypeLayout(kind: ptkObject, pirTy: "ptr", nimType: t, size: 8, align: if isPacked: 1 else: 8,
                        isAgg: true, isPacked: isPacked)
    # Register placeholder early to break recursive ref/ptr cycles
    tc.layouts[k] = res
    var off = 0
    var maxA = 1
    let hasHdr = hasObjectTypeHeader(t)
    res.hasTypeHeader = hasHdr

    # Inherit base class fields (and m_type header) first
    if t.len > 0 and t.baseClass != nil:
      var baseT = skipNimType(t.baseClass)
      if baseT != nil and baseT.kind in {tyRef, tyPtr} and baseT.len > 0:
        baseT = skipNimType(baseT.last)
      let bl = tc.getLayout(baseT)
      res.hasTypeHeader = bl.hasTypeHeader or hasHdr
      res.fields = bl.fields
      off = bl.size
      if not isPacked:
        maxA = max(maxA, bl.align)
    elif hasHdr:
      # Reserve offset 0 for m_type: ptr (const NimTypeInfo *)
      off = ptrB
      if not isPacked:
        maxA = ptrB

    # Special case: Exception base fields (ensure msg: NimStr at offset 8 matches NimExcObj!)
    if t.sym != nil and t.sym.name.s == "Exception" and res.fields.len == 0:
      if off < ptrB:
        off = ptrB
        if not isPacked: maxA = max(maxA, ptrB)

    if t.n != nil:
      tc.collectRecFields(t.n, off, maxA, res.fields, isPacked)

    if isPacked:
      res.size = max(1, off)
      res.align = 1
    else:
      res.size = max(1, alignUp(off, maxA))
      res.align = maxA
    for i, f in res.fields:
      if f.sym != nil: res.fieldById[symKey(f.sym)] = i
      res.fieldByName[f.name.toLowerAscii()] = i
    return res
  else:
    res = PirTypeLayout(kind: ptkSInt, pirTy: ptrInt, size: ptrB, align: ptrB, isSigned: true)

  res.nimType = t
  tc.layouts[k] = res
  result = res

proc needsDeepCopyAux(tc: TypeCache; rawType: PType; visited: var HashSet[ItemKey]): bool =
  if rawType == nil: return false
  let l = tc.getLayout(rawType)
  case l.kind
  of ptkStr, ptkSeq: return true
  of ptkArray:
    if l.arrayLen <= 0 or l.elemType == nil: return false
    return tc.needsDeepCopyAux(l.elemType, visited)
  of ptkObject, ptkTuple:
    let k = typeKey(l.nimType)
    if k in visited: return false
    visited.incl(k)
    for f in l.fields:
      if tc.needsDeepCopyAux(f.typ, visited):
        return true
    return false
  else:
    return false

proc needsDeepCopy*(tc: TypeCache; rawType: PType): bool =
  var visited = initHashSet[ItemKey]()
  tc.needsDeepCopyAux(rawType, visited)

proc hasAnyTypeHeaderAux(tc: TypeCache; rawType: PType; visited: var HashSet[ItemKey]): bool =
  if rawType == nil: return false
  let l = tc.getLayout(rawType)
  case l.kind
  of ptkObject:
    if l.hasTypeHeader: return true
    let k = typeKey(l.nimType)
    if k in visited: return false
    visited.incl(k)
    for f in l.fields:
      if tc.hasAnyTypeHeaderAux(f.typ, visited):
        return true
    return false
  of ptkTuple:
    let k = typeKey(l.nimType)
    if k in visited: return false
    visited.incl(k)
    for f in l.fields:
      if tc.hasAnyTypeHeaderAux(f.typ, visited):
        return true
    return false
  of ptkArray:
    if l.arrayLen <= 0 or l.elemType == nil: return false
    return tc.hasAnyTypeHeaderAux(l.elemType, visited)
  else:
    return false

proc hasAnyTypeHeader*(tc: TypeCache; rawType: PType): bool =
  var visited = initHashSet[ItemKey]()
  tc.hasAnyTypeHeaderAux(rawType, visited)

proc findField*(l: PirTypeLayout; sym: PSym; name: string): int =
  if sym != nil:
    let sk = symKey(sym)
    if sk in l.fieldById:
      return l.fieldById[sk]
  let low = name.toLowerAscii()
  if low in l.fieldByName:
    return l.fieldByName[low]
  # Nim is style-insensitive (foo_bar == fooBar)
  let norm = low.replace("_", "")
  for i, f in l.fields:
    if f.name.toLowerAscii().replace("_", "") == norm:
      return i
  return -1

proc getOrEmitTypeInfo*(tc: TypeCache; rawType: PType): string =
  ## Emits a static NimTypeInfo { base: ptr, name: ptr } for `of` and exception matching.
  var t = skipNimType(rawType)
  if t != nil and t.kind in {tyRef, tyPtr} and t.len > 0:
    t = skipNimType(t.last)
  if t == nil: return "null"
  let k = typeKey(t)
  if k in tc.typeInfos: return tc.typeInfos[k]

  let ks = itemKeyStr(k)
  let tname = if t.sym != nil: t.sym.name.s else: "Object_" & ks
  let sym = "@__nti_" & sanitizeIdent(tname) & "_" & ks
  tc.typeInfos[k] = sym

  var baseSym = "0"
  if t.kind == tyObject and t.len > 0 and t.baseClass != nil:
    let bs = tc.getOrEmitTypeInfo(t.baseClass)
    if bs != "null": baseSym = bs

  let nameSym = tc.w.internCStr(tname)
  let baseField = if baseSym == "0": "    .ptr null" else: "    .ptr " & baseSym
  tc.w.emitDeclOnce("nti_" & sym,
    ".rodata " & sym & ", align 8\n" &
    baseField & "\n" &
    "    .ptr " & nameSym & "\n" &
    ".enddata")
  result = sym

proc getOrEmitPirType*(tc: TypeCache; rawType: PType): string =
  ## Emits a PIR `.type @__nty_...` layout declaration for an aggregate type (for retbuf/byval),
  ## or returns the scalar PIR type name for non-aggregates.
  let l = tc.getLayout(rawType)
  if not l.isAgg:
    return l.pirTy
  let t = skipNimType(rawType)
  let k = typeKey(t)
  if k in tc.pirTypes:
    return tc.pirTypes[k]
  let sym = "@__nty_" & itemKeyStr(k)
  if k in tc.visitingPirTypes:
    return sym
  tc.visitingPirTypes[k] = true
  var decl = ""
  let sz = max(1, l.size)
  var al = 1
  while al < max(1, l.align) and al < 4096:
    al = al shl 1
  case l.kind
  of ptkStr, ptkSeq:
    decl = ".type " & sym & ", layout, size 16, align 8\n" &
           "    .at 0, i64\n" &
           "    .at 8, ptr\n" &
           ".endtype"
  of ptkOpenArray:
    decl = ".type " & sym & ", layout, size 16, align 8\n" &
           "    .at 0, ptr\n" &
           "    .at 8, i64\n" &
           ".endtype"
  of ptkClosure:
    decl = ".type " & sym & ", layout, size 16, align 8\n" &
           "    .at 0, ptr\n" &
           "    .at 8, ptr\n" &
           ".endtype"
  of ptkArray:
    if l.arrayLen > 0 and l.elemType != nil:
      let elRef = tc.getOrEmitPirType(l.elemType)
      decl = ".type " & sym & ", array, " & $l.arrayLen & ", " & elRef
    else:
      decl = ".type " & sym & ", layout, size " & $sz & ", align " & $al & "\n.endtype"
  of ptkLargeSet:
    decl = ".type " & sym & ", array, " & $sz & ", i8"
  of ptkObject, ptkTuple:
    decl = ".type " & sym & ", layout, size " & $sz & ", align " & $al & "\n"
    if l.hasTypeHeader and tc.w.ptrBytes <= sz:
      decl.add("    .at 0, ptr\n")
    for f in l.fields:
      let fl = tc.getLayout(f.typ)
      if fl.kind == ptkVoid or f.size <= 0 or f.offset + f.size > sz:
        continue
      let fk = typeKey(skipNimType(f.typ))
      if fk in tc.visitingPirTypes:
        continue
      let fRef = tc.getOrEmitPirType(f.typ)
      decl.add("    .at " & $f.offset & ", " & fRef & "\n")
    decl.add(".endtype")
  else:
    decl = ".type " & sym & ", layout, size " & $sz & ", align " & $al & "\n.endtype"
  tc.visitingPirTypes.del(k)
  tc.pirTypes[k] = sym
  tc.w.emitDeclOnce("nty_" & sym, decl)
  return sym

proc dbgTypeForLayout*(l: PirTypeLayout): string =
  if l == nil or l.kind == ptkVoid: return "void"
  case l.kind
  of ptkBool: return "!t_bool"
  of ptkChar: return "!t_char"
  of ptkSInt:
    case l.pirTy
    of "i8":  return "!t_i8"
    of "i16": return "!t_i16"
    of "i32": return "!t_i32"
    else:     return "!t_i64"
  of ptkUInt, ptkSmallSet:
    case l.pirTy
    of "i8":  return "!t_u8"
    of "i16": return "!t_u16"
    of "i32": return "!t_u32"
    else:     return "!t_u64"
  of ptkFloat:
    if l.pirTy == "f32": return "!t_f32"
    else: return "!t_f64"
  else:
    return "!t_ptr"
