# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

## PIR v1.0.0 HIR multi-stream emitter for nim-pir.

import std/[strutils, tables, sets, math]

type
  PirFuncFrame* = object
    header*: string
    dbgScope*: string
    dbgFileId*: int
    entryAllocas*: string
    body*: string
    terminated*: bool

  PirWriter* = ref object
    targetTriple*: string
    ptrBytes*: int
    bigEndian*: bool
    headerBuf*: string
    dbgBuf*: string
    moduleBuf*: string
    dataBuf*: string
    funcsBuf*: string
    funcStack*: seq[PirFuncFrame]
    declOnce*: HashSet[string]
    cstrInterns*: Table[string, string]
    nimStrInterns*: Table[string, string]
    fileIds*: Table[string, int]
    nextFileId*: int
    freshCounter*: int
    dbgCounter*: int
    dbgCuEmitted*: bool

proc newPirWriter*(triple: string): PirWriter =
  var ptrB = 8
  if triple.startsWith("avr") or triple.startsWith("msp430") or
     triple.startsWith("i8051") or triple.startsWith("pic"):
    ptrB = 2
  elif triple.startsWith("i386") or triple.startsWith("arm-") or
       triple.startsWith("armv") or triple.startsWith("thumb") or
       triple.startsWith("riscv32") or triple.startsWith("powerpc-") or
       triple.startsWith("m68k") or triple.startsWith("sparc-") or
       triple.startsWith("mips-") or triple.startsWith("mipsel") or
       triple.startsWith("xtensa"):
    ptrB = 4
  let be = triple.startsWith("s390x") or triple.startsWith("m68k") or
           triple.startsWith("sparc") or triple.startsWith("powerpc-") or
           triple.startsWith("powerpc64-") or triple.startsWith("mips-") or
           triple.startsWith("mips64-")
  result = PirWriter(
    targetTriple: triple,
    ptrBytes: ptrB,
    bigEndian: be,
    declOnce: initHashSet[string](),
    cstrInterns: initTable[string, string](),
    nimStrInterns: initTable[string, string](),
    fileIds: initTable[string, int](),
    nextFileId: 1,
    freshCounter: 0,
    dbgCounter: 0,
    dbgCuEmitted: false
  )
  result.headerBuf.add(".target \"" & triple & "\"\n")

proc ptrIntTy*(w: PirWriter): string {.inline.} =
  if w.ptrBytes == 8: "i64"
  elif w.ptrBytes == 4: "i32"
  else: "i16"

proc fresh*(w: PirWriter; prefix = "%t"): string =
  result = prefix & $w.freshCounter
  inc w.freshCounter

proc sanitizeIdent*(s: string): string =
  result = newStringOfCap(s.len + 4)
  for c in s:
    if c in {'a'..'z', 'A'..'Z', '0'..'9', '_'}:
      result.add(c)
    else:
      result.add('_')
  if result.len == 0 or result[0] in {'0'..'9'}:
    result = "_" & result

proc pirEscapeBytes*(s: string): string =
  result = newStringOfCap(s.len + 2)
  result.add('"')
  for ch in s:
    let b = ord(ch)
    case ch
    of '\\': result.add("\\\\")
    of '"':  result.add("\\\"")
    of '\n': result.add("\\n")
    of '\r': result.add("\\r")
    of '\t': result.add("\\t")
    of '\0': result.add("\\0")
    else:
      if b >= 0x20 and b <= 0x7E:
        result.add(ch)
      else:
        result.add("\\x" & toHex(b, 2).toLowerAscii())
  result.add('"')

proc pirSym*(s: string): string =
  if s.len > 0 and s[0] == '@': return s
  var bare = s.len > 0 and s[0] in {'a'..'z', 'A'..'Z', '_'}
  if bare:
    for i in 1..<s.len:
      if s[i] notin {'a'..'z', 'A'..'Z', '0'..'9', '_'}:
        bare = false
        break
  if bare: "@" & s
  else: "@" & pirEscapeBytes(s)

proc fmtF32Hex*(v: float64): string =
  let f = float32(v)
  let bits = cast[uint32](f)
  result = "f32:0x" & toHex(bits, 8).toLowerAscii()

proc fmtF64Hex*(v: float64): string =
  let bits = cast[uint64](v)
  result = "f64:0x" & toHex(bits, 16).toLowerAscii()

proc registerFile*(w: PirWriter; path: string): int =
  if path in w.fileIds: return w.fileIds[path]
  result = w.nextFileId
  inc w.nextFileId
  w.fileIds[path] = result
  w.headerBuf.add(".file " & $result & ", " & pirEscapeBytes(path) & "\n")

proc emitDbg*(w: PirWriter; line: string) =
  w.dbgBuf.add(line)
  if not line.endsWith("\n"): w.dbgBuf.add('\n')

proc freshDbg*(w: PirWriter; prefix: string): string =
  result = "!" & prefix & $w.dbgCounter
  inc w.dbgCounter

proc ensureDbgCu*(w: PirWriter; dir: string; optLevel = 0) =
  if w.dbgCuEmitted: return
  w.dbgCuEmitted = true
  w.emitDbg(".dbg_cu !cu0, producer=\"nim-pir 1.0\", lang=\"nim\", dir=" &
            pirEscapeBytes(dir) & ", opt=" & $optLevel)
  w.emitDbg(".dbg_base !t_bool, name=\"bool\", bits=8, enc=bool")
  w.emitDbg(".dbg_base !t_char, name=\"char\", bits=8, enc=char")
  w.emitDbg(".dbg_base !t_i8, name=\"int8\", bits=8, enc=signed")
  w.emitDbg(".dbg_base !t_i16, name=\"int16\", bits=16, enc=signed")
  w.emitDbg(".dbg_base !t_i32, name=\"int32\", bits=32, enc=signed")
  w.emitDbg(".dbg_base !t_i64, name=\"int64\", bits=64, enc=signed")
  w.emitDbg(".dbg_base !t_u8, name=\"uint8\", bits=8, enc=unsigned")
  w.emitDbg(".dbg_base !t_u16, name=\"uint16\", bits=16, enc=unsigned")
  w.emitDbg(".dbg_base !t_u32, name=\"uint32\", bits=32, enc=unsigned")
  w.emitDbg(".dbg_base !t_u64, name=\"uint64\", bits=64, enc=unsigned")
  w.emitDbg(".dbg_base !t_f32, name=\"float32\", bits=32, enc=float")
  w.emitDbg(".dbg_base !t_f64, name=\"float64\", bits=64, enc=float")
  w.emitDbg(".dbg_base !t_ptr, name=\"pointer\", bits=" & $(w.ptrBytes * 8) & ", enc=address")

proc emitModule*(w: PirWriter; line: string) =
  w.moduleBuf.add(line)
  if not line.endsWith("\n"): w.moduleBuf.add('\n')

proc emitDeclOnce*(w: PirWriter; key, text: string) =
  if key in w.declOnce: return
  w.declOnce.incl(key)
  w.emitModule(text)

proc internCStr*(w: PirWriter; s: string): string =
  if s in w.cstrInterns: return w.cstrInterns[s]
  let sym = w.fresh("@__cstr_")
  w.cstrInterns[s] = sym
  w.dataBuf.add(".rodata " & sym & ", align 1\n")
  if s.len == 0:
    w.dataBuf.add("    .bytes 0\n")
  else:
    w.dataBuf.add("    .bytes " & pirEscapeBytes(s) & ", 0\n")
  w.dataBuf.add(".enddata\n")
  result = sym

proc internNimStrPayload*(w: PirWriter; s: string): string =
  ## Interns an immortal NimStrPayload: { i64 cap (with literal flag bit 62), bytes..., 0 }
  if s in w.nimStrInterns: return w.nimStrInterns[s]
  let sym = w.fresh("@__nstr_")
  w.nimStrInterns[s] = sym
  let capVal = uint64(s.len) or (1'u64 shl 62)
  w.dataBuf.add(".rodata " & sym & ", align 8\n")
  w.dataBuf.add("    .i64 " & $capVal & "\n")
  if s.len == 0:
    w.dataBuf.add("    .bytes 0\n")
  else:
    w.dataBuf.add("    .bytes " & pirEscapeBytes(s) & ", 0\n")
  w.dataBuf.add(".enddata\n")
  result = sym

proc beginFunc*(w: PirWriter; header: string; dbgScope = ""; dbgFileId = 0) =
  w.funcStack.add(PirFuncFrame(
    header: header,
    dbgScope: dbgScope,
    dbgFileId: dbgFileId,
    entryAllocas: "",
    body: "",
    terminated: false
  ))

proc endFunc*(w: PirWriter) =
  if w.funcStack.len == 0: return
  let f = w.funcStack.pop()
  w.funcsBuf.add(f.header & "\nentry:\n")
  if f.entryAllocas.len > 0:
    w.funcsBuf.add(f.entryAllocas)
  if f.body.len > 0:
    w.funcsBuf.add(f.body)
  w.funcsBuf.add(".endproc\n\n")

proc curDbgScope*(w: PirWriter): string {.inline.} =
  if w.funcStack.len > 0: w.funcStack[^1].dbgScope else: ""

proc curDbgFileId*(w: PirWriter): int {.inline.} =
  if w.funcStack.len > 0: w.funcStack[^1].dbgFileId else: 0

proc isTerminated*(w: PirWriter): bool {.inline.} =
  w.funcStack.len > 0 and w.funcStack[^1].terminated

proc allocaBytes*(w: PirWriter; nbytes, align: int): string =
  result = w.fresh("%slot_")
  if w.funcStack.len == 0: return
  let sz = max(1, nbytes)
  let al = max(1, align)
  w.funcStack[^1].entryAllocas.add("    " & result & " = alloca.ptr " & $sz & ", align " & $al & "\n")

proc allocaTy*(w: PirWriter; pirTy: string; align: int): string =
  result = w.fresh("%slot_")
  if w.funcStack.len == 0: return
  let al = max(1, align)
  w.funcStack[^1].entryAllocas.add("    " & result & " = alloca " & pirTy & ", align " & $al & "\n")

proc emitDbgDeclare*(w: PirWriter; dbgVarId, slot: string) =
  if w.funcStack.len == 0 or dbgVarId.len == 0 or slot.len == 0: return
  w.funcStack[^1].entryAllocas.add("    .dbg_declare " & dbgVarId & ", " & slot & "\n")

proc bareLabel*(lbl: string): string {.inline.} =
  result = lbl
  while result.len > 0 and result[0] == '.':
    result = result[1..^1]

proc emitLabel*(w: PirWriter; lbl: string) =
  if w.funcStack.len == 0: return
  var s = bareLabel(lbl)
  if not s.endsWith(":"): s.add(':')
  w.funcStack[^1].body.add(s & "\n")
  w.funcStack[^1].terminated = false

proc emitInst*(w: PirWriter; line: string) =
  if w.funcStack.len == 0 or w.funcStack[^1].terminated: return
  w.funcStack[^1].body.add("    " & line & "\n")

proc emitTerm*(w: PirWriter; line: string) =
  if w.funcStack.len == 0 or w.funcStack[^1].terminated: return
  w.funcStack[^1].body.add("    " & line & "\n")
  w.funcStack[^1].terminated = true

proc beginSwitch*(w: PirWriter; intTy, scrut, defLbl: string) =
  if w.funcStack.len == 0 or w.funcStack[^1].terminated: return
  w.funcStack[^1].body.add("    switch." & intTy & " " & scrut & ", " & bareLabel(defLbl) & "\n")

proc emitSwitchCase*(w: PirWriter; valStr, targetLbl: string) =
  if w.funcStack.len == 0 or w.funcStack[^1].terminated: return
  w.funcStack[^1].body.add("        .case " & valStr & ", " & bareLabel(targetLbl) & "\n")

proc emitSwitchRange*(w: PirWriter; isSigned: bool; loStr, hiStr, targetLbl: string) =
  if w.funcStack.len == 0 or w.funcStack[^1].terminated: return
  let dir = if isSigned: ".range_s " else: ".range_u "
  w.funcStack[^1].body.add("        " & dir & loStr & ", " & hiStr & ", " & bareLabel(targetLbl) & "\n")

proc endSwitch*(w: PirWriter) =
  if w.funcStack.len == 0 or w.funcStack[^1].terminated: return
  w.funcStack[^1].body.add("    .endswitch\n")
  w.funcStack[^1].terminated = true

proc emitFallthrough*(w: PirWriter; lbl: string) =
  if w.funcStack.len == 0 or w.funcStack[^1].terminated: return
  w.emitTerm("jmp " & bareLabel(lbl))

proc emitLoc*(w: PirWriter; fileId, line, col: int) =
  if fileId > 0 and line > 0 and not w.isTerminated():
    let sc = w.curDbgScope()
    if sc.len > 0:
      w.emitInst(".loc " & $fileId & ", " & $line & ", " & $max(1, col) & ", scope " & sc)
    else:
      w.emitInst(".loc " & $fileId & ", " & $line & ", " & $max(1, col))

proc finish*(w: PirWriter): string =
  result = ""
  if w.headerBuf.len > 0:
    result.add(w.headerBuf)
    result.add('\n')
  if w.dbgBuf.len > 0:
    result.add(w.dbgBuf)
    result.add('\n')
  if w.moduleBuf.len > 0:
    result.add(w.moduleBuf)
    result.add('\n')
  if w.dataBuf.len > 0:
    result.add(w.dataBuf)
    result.add('\n')
  result.add(w.funcsBuf)
