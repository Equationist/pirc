# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

## Nim transformed PNode AST -> PIR v1.0.0 HIR code generator.

import std/[tables, sets, strutils, os, algorithm]
import compiler/[ast, types, options, idents, modulegraphs, passes,
                 transf, lineinfos, msgs, renderer, pathutils,
                 int128, cgmeth]
import pir_writer, pir_types

type
  PirVal* = object
    reg*: string
    typ*: PType
    layout*: PirTypeLayout

  LocalVar = object
    slot*: string      # ptr to local storage (or directly the ptr for var-params)
    typ*: PType
    layout*: PirTypeLayout
    isVarParam*: bool  # true => slot holds the pointer to caller's storage (already deref'd ptr)

  BlockTarget = object
    sym*: PSym         # nil for unnamed loops
    breakLbl*: string
    contLbl*: string   # empty for non-loop blocks
    resSlot*: string   # non-empty for block expressions
    finallyDepth*: int

  ProcEntry = object
    sym*: PSym
    idgen*: IdGenerator

  ModInitEntry = object
    module*: PSym
    idgen*: IdGenerator
    stmts*: seq[PNode]

  PirCodegen* = ref object
    graph*: ModuleGraph
    w*: PirWriter
    tc*: TypeCache
    debugInfo*: bool
    dumpAst*: bool
    optLevel*: int
    mainFileId*: int

    # Collected module top-level statements and reachable procs
    modInits*: seq[ModInitEntry]
    modInitIdx*: Table[int, int]         # module.position -> index in modInits
    modInitOrder*: seq[int]              # post-order (dependencies before dependents)
    procQueue*: seq[ProcEntry]
    queuedProcs*: HashSet[ItemKey]
    emittedProcs*: HashSet[ItemKey]
    emittedGlobals*: Table[ItemKey, string]
    initializedGlobalConsts*: HashSet[ItemKey]
    declaredExterns*: HashSet[string]
    deepCopyProcs*: Table[ItemKey, string]
    deepCopyQueue*: seq[tuple[symName: string, typ: PType]]
    emittedDeepCopy*: HashSet[ItemKey]

    # Current function lowering state
    curProc*: PSym
    curIdgen*: IdGenerator
    curRetLayout*: PirTypeLayout
    curUsesSret*: bool
    curResultSlot*: string
    curResultLayout*: PirTypeLayout
    locals*: Table[ItemKey, LocalVar]
    blocks*: seq[BlockTarget]
    deferStack*: seq[seq[PNode]]
    finallyStack*: seq[tuple[finNode: PNode, popExc: bool, clearExc: bool]]

  PirPassCtx = ref object of TPassContext
    cg*: PirCodegen
    module*: PSym

proc newPirCodegen*(graph: ModuleGraph; tinfo: PirTargetInfo; debugInfo, dumpAst: bool;
                    optLevel = 0): PirCodegen =
  let w = newPirWriter(tinfo)
  let tc = newTypeCache(w, graph.config)
  var mainFid = 0
  if debugInfo:
    let mainPath = $graph.config.projectFull
    let projDir = if mainPath.len > 0: parentDir(mainPath) else: getCurrentDir()
    if mainPath.len > 0:
      mainFid = w.registerFile(mainPath)
    else:
      mainFid = w.registerFile("main.nim")
    w.ensureDbgCu(projDir, optLevel)
  PirCodegen(
    graph: graph,
    w: w,
    tc: tc,
    debugInfo: debugInfo,
    dumpAst: dumpAst,
    optLevel: optLevel,
    mainFileId: mainFid,
    modInitIdx: initTable[int, int](),
    queuedProcs: initHashSet[ItemKey](),
    emittedProcs: initHashSet[ItemKey](),
    emittedGlobals: initTable[ItemKey, string](),
    initializedGlobalConsts: initHashSet[ItemKey](),
    declaredExterns: initHashSet[string](),
    deepCopyProcs: initTable[ItemKey, string](),
    emittedDeepCopy: initHashSet[ItemKey](),
    locals: initTable[ItemKey, LocalVar]()
  )

proc stripAtSym(s: string): string =
  result = s
  if result.startsWith("@"): result = result[1..^1]
  if result.len >= 2 and result[0] == '"' and result[^1] == '"':
    result = result[1..^2]

proc dbgFileForInfo(cg: PirCodegen; info: TLineInfo; fallbackFid: int): tuple[fid: int, line: int] =
  var fid = fallbackFid
  var line = 1
  if info.line > 0'u16:
    line = int(info.line)
    let path = toFullPath(cg.graph.config, info)
    if path.len > 0:
      fid = cg.w.registerFile(path)
  if fid <= 0:
    fid = if cg.mainFileId > 0: cg.mainFileId else: cg.w.registerFile("main.nim")
  return (fid, line)

proc emitDbgProc(cg: PirCodegen; name, linkSym: string; info: TLineInfo;
                 retDbgTy: string; paramDbgTys: seq[string]): tuple[spId: string, fid: int] =
  if not cg.debugInfo: return ("", 0)
  let loc = cg.dbgFileForInfo(info, cg.mainFileId)
  let ftId = cg.w.freshDbg("ft_")
  let spId = cg.w.freshDbg("sp_")
  cg.w.emitDbg(".dbg_proc_type " & ftId & ", ret=" & retDbgTy & ", params=(" & paramDbgTys.join(", ") & ")")
  cg.w.emitDbg(".dbg_proc " & spId & ", name=" & pirEscapeBytes(name) &
               ", link=" & pirEscapeBytes(stripAtSym(linkSym)) &
               ", file=" & $loc.fid & ", line=" & $loc.line &
               ", type=" & ftId & ", scope=!cu0")
  return (spId, loc.fid)

proc emitDbgLocalVar(cg: PirCodegen; sym: PSym; slot: string; l: PirTypeLayout; argIdx = 0) =
  if not cg.debugInfo or sym == nil or slot.len == 0: return
  let sc = cg.w.curDbgScope()
  if sc.len == 0: return
  if l == nil or l.kind == ptkVoid: return
  let loc = cg.dbgFileForInfo(sym.info, cg.w.curDbgFileId())
  let varId = cg.w.freshDbg("v_")
  let dbgTy = dbgTypeForLayout(l)
  let argClause = if argIdx > 0: ", arg=" & $argIdx else: ""
  cg.w.emitDbg(".dbg_var " & varId & ", name=" & pirEscapeBytes(sym.name.s) &
               ", type=" & dbgTy & ", file=" & $loc.fid & ", line=" & $loc.line &
               ", scope=" & sc & argClause)
  cg.w.emitDbgDeclare(varId, slot)

proc getEnclosingModule(s: PSym): PSym =
  result = s
  while result != nil and result.kind != skModule:
    result = result.owner

proc isInNimLib(conf: ConfigRef; s: PSym): bool =
  let m = getEnclosingModule(s)
  if m == nil: return false
  if sfSystemModule in m.flags: return true
  if conf == nil: return false
  let libDir = normalizedPath($conf.libpath)
  if libDir.len == 0: return false
  var fullPath = ""
  if m.position >= 0 and m.position < conf.m.fileInfos.len:
    fullPath = toFullPath(conf, FileIndex(m.position))
  if fullPath.len == 0:
    fullPath = toFullPath(conf, m.info)
  if fullPath.len == 0: return false
  let normFull = normalizedPath(fullPath)
  let prefix = if libDir.endsWith($DirSep): libDir else: libDir & $DirSep
  normFull.startsWith(prefix)

proc isSystemLikeModule(cg: PirCodegen; s: PSym): bool =
  let m = getEnclosingModule(s)
  if m == nil: return false
  if sfSystemModule in m.flags: return true
  if not isInNimLib(cg.graph.config, m): return false
  let nm = m.name.s
  if nm in ["system", "assertions", "dollars", "formatfloat", "digitsutils",
            "dragonbox", "schubfach", "widestrs", "io", "syncio", "iterators",
            "exceptions", "memory", "syslocks", "ansi_c", "threads", "channels_builtin",
            "typedthreads", "osalloc", "alloc", "avltree", "cellseqs_v2", "strs_v2",
            "seqs_v2", "arc", "orc", "excpt", "fatal", "mmdisp", "oserrors",
            "objectdollar", "enumutils", "sysstr", "arithmetics", "comparisons",
            "countbits_impl", "bitops_utils", "inclrtl", "repr_v2", "stacktraces",
            "coro_detection", "gc_common", "gc_ms", "gc_regions", "cgprocs",
            "sysatomics", "threadtypes", "ctypes", "since", "miscdollars"]:
    return true
  return false

proc extCSymName(s: PSym): string =
  if s == nil: return "anon"
  if s.loc.snippet.len > 0:
    var nm = s.loc.snippet
    if "$1" in nm:
      nm = nm.replace("$1", s.name.s)
    elif '$' in nm:
      nm = s.name.s
    return nm
  return s.name.s

proc isCAbiProc(fnTyp: PType; isImport = false): bool {.inline.} =
  isImport or (fnTyp != nil and fnTyp.kind == tyProc and fnTyp.callConv == ccCdecl)

proc hasCAbiAggSignature(cg: PirCodegen; fnTyp: PType): bool =
  if fnTyp == nil or fnTyp.kind != tyProc: return false
  if cg.tc.getLayout(fnTyp.returnType).isAgg: return true
  for i in 1..<fnTyp.len:
    let pt = fnTyp[i]
    if pt != nil and pt.kind != tyVar and cg.tc.getLayout(pt).isAgg:
      return true
  return false

proc needsExportcCAbiThunk(cg: PirCodegen; s: PSym): bool =
  if s == nil or sfExportc notin s.flags or sfImportc in s.flags: return false
  let fnTyp = skipNimType(s.typ)
  if fnTyp == nil or fnTyp.kind != tyProc: return false
  fnTyp.callConv != ccCdecl and cg.hasCAbiAggSignature(fnTyp)

proc internalSymPirName(s: PSym): string =
  let base = sanitizeIdent(s.name.s)
  "@nim_" & base & "_" & itemKeyStr(symKey(s))

proc symPirName*(cg: PirCodegen; s: PSym): string =
  if s == nil: return "@_anon"
  if sfImportc in s.flags:
    return pirSym(extCSymName(s))
  if sfExportc in s.flags:
    if cg.needsExportcCAbiThunk(s):
      return internalSymPirName(s)
    return pirSym(extCSymName(s))
  internalSymPirName(s)

proc isRuntimeHookName(s: PSym): bool =
  if s == nil: return false
  let nm = s.name.s
  if nm in ["failedAssertImpl", "raiseAssert", "quit",
            "getCurrentException", "getCurrentExceptionMsg",
            "nimBorrowCurrentException", "paramCount", "paramStr",
            "=destroy", "=copy", "=sink", "=dup", "=wasMoved",
            "writeLine", "write", "flushFile"]:
    return true
  return false

proc emitRuntimeExterns(cg: PirCodegen) =
  cg.w.emitDeclOnce("nim_rt_externs", """
.proc extern @malloc (%sz: i64) : ptr, cc "c"
.proc extern @calloc (%n: i64, %sz: i64) : ptr, cc "c"
.proc extern @free (%p: ptr) : void, cc "c"
.proc extern @memcmp (%a: ptr, %b: ptr, %n: i64) : i32, cc "c", signext
.proc extern @strlen (%s: ptr) : i64, cc "c"
.proc extern @sin (%x: f64) : f64, cc "c"
.proc extern @cos (%x: f64) : f64, cc "c"
.proc extern @tan (%x: f64) : f64, cc "c"
.proc extern @pow (%x: f64, %y: f64) : f64, cc "c"
.proc extern @exp (%x: f64) : f64, cc "c"
.proc extern @log (%x: f64) : f64, cc "c"
.proc extern @log10 (%x: f64) : f64, cc "c"
.proc extern @log2 (%x: f64) : f64, cc "c"
.proc extern @atan2 (%y: f64, %x: f64) : f64, cc "c"
.proc extern @fmod (%x: f64, %y: f64) : f64, cc "c"
.proc extern @__pir_setjmp (%buf: ptr) : i32, cc "c", returns_twice, signext

.proc extern @__nim_init (%argc: i32 signext, %argv: ptr) : void, cc "c"
.proc extern @__nim_param_count () : i64, cc "c"
.proc extern @__nim_param_str (%out: ptr, %idx: i64) : void, cc "c"
.proc extern @__nim_quit (%code: i64) : void, cc "c"
.proc extern @__nim_panic (%msg: ptr) : void, cc "c"
.proc extern @__nim_assert_fail (%msg: ptr) : void, cc "c"

.proc extern @__nim_alloc (%sz: i64) : ptr, cc "c"
.proc extern @__nim_alloc0 (%sz: i64) : ptr, cc "c"
.proc extern @__nim_realloc (%p: ptr, %old: i64, %nw: i64) : ptr, cc "c"
.proc extern @__nim_dealloc (%p: ptr) : void, cc "c"
.proc extern @__nim_new_obj (%sz: i64, %ti: ptr) : ptr, cc "c"
.proc extern @__nim_is_subtype (%sub: ptr, %tgt: ptr) : i8, cc "c", zeroext

.proc extern @__nim_str_new (%out: ptr, %len: i64) : void, cc "c"
.proc extern @__nim_str_new_cap (%out: ptr, %cap: i64) : void, cc "c"
.proc extern @__nim_str_from_buf (%out: ptr, %buf: ptr, %len: i64) : void, cc "c"
.proc extern @__nim_str_from_cstr (%out: ptr, %s: ptr) : void, cc "c"
.proc extern @__nim_str_copy (%dst: ptr, %src: ptr) : void, cc "c"
.proc extern @__nim_str_set_len (%s: ptr, %nlen: i64) : void, cc "c"
.proc extern @__nim_str_append_char (%dst: ptr, %ch: i8 zeroext) : void, cc "c"
.proc extern @__nim_str_append_str (%dst: ptr, %src: ptr) : void, cc "c"
.proc extern @__nim_str_concat (%out: ptr, %a: ptr, %b: ptr) : void, cc "c"
.proc extern @__nim_str_substr (%out: ptr, %s: ptr, %first: i64, %last: i64) : void, cc "c"
.proc extern @__nim_str_cstr (%s: ptr) : ptr, cc "c"
.proc extern @__nim_str_mut_data (%s: ptr) : ptr, cc "c"
.proc extern @__nim_str_cmp (%a: ptr, %b: ptr) : i32, cc "c", signext
.proc extern @__nim_str_eq (%a: ptr, %b: ptr) : i8, cc "c", zeroext
.proc extern @__nim_cstr_eq (%a: ptr, %b: ptr) : i8, cc "c", zeroext
.proc extern @__nim_int_to_str (%out: ptr, %v: i64) : void, cc "c"
.proc extern @__nim_uint_to_str (%out: ptr, %v: i64) : void, cc "c"
.proc extern @__nim_float_to_str (%out: ptr, %v: f64) : void, cc "c"
.proc extern @__nim_bool_to_str (%out: ptr, %b: i8 zeroext) : void, cc "c"
.proc extern @__nim_char_to_str (%out: ptr, %ch: i8 zeroext) : void, cc "c"
.proc extern @__nim_echo_str (%s: ptr) : void, cc "c"
.proc extern @__nim_echo_nl () : void, cc "c"
.proc extern @__nim_get_stdin () : ptr, cc "c"
.proc extern @__nim_get_stdout () : ptr, cc "c"
.proc extern @__nim_get_stderr () : ptr, cc "c"
.proc extern @__nim_file_write_str (%f: ptr, %s: ptr) : void, cc "c"
.proc extern @__nim_file_write_nl (%f: ptr) : void, cc "c"
.proc extern @__nim_file_flush (%f: ptr) : void, cc "c"

.proc extern @__nim_seq_new (%out: ptr, %len: i64, %esz: i64) : void, cc "c"
.proc extern @__nim_seq_new_cap (%out: ptr, %cap: i64, %esz: i64) : void, cc "c"
.proc extern @__nim_seq_set_len (%s: ptr, %nlen: i64, %esz: i64) : void, cc "c"
.proc extern @__nim_seq_copy (%dst: ptr, %src: ptr, %esz: i64) : void, cc "c"
.proc extern @__nim_seq_add (%s: ptr, %elem: ptr, %esz: i64) : void, cc "c"
.proc extern @__nim_seq_data (%s: ptr) : ptr, cc "c"
.proc extern @__nim_seq_concat (%out: ptr, %a: ptr, %b: ptr, %esz: i64) : void, cc "c"

.proc extern @__nim_set_in (%s: ptr, %idx: i64, %nb: i64) : i8, cc "c", zeroext
.proc extern @__nim_set_incl (%s: ptr, %idx: i64, %nb: i64) : void, cc "c"
.proc extern @__nim_set_excl (%s: ptr, %idx: i64, %nb: i64) : void, cc "c"
.proc extern @__nim_set_card (%s: ptr, %nb: i64) : i64, cc "c"
.proc extern @__nim_set_union (%dst: ptr, %a: ptr, %b: ptr, %nb: i64) : void, cc "c"
.proc extern @__nim_set_inter (%dst: ptr, %a: ptr, %b: ptr, %nb: i64) : void, cc "c"
.proc extern @__nim_set_diff (%dst: ptr, %a: ptr, %b: ptr, %nb: i64) : void, cc "c"
.proc extern @__nim_set_symdiff (%dst: ptr, %a: ptr, %b: ptr, %nb: i64) : void, cc "c"
.proc extern @__nim_set_eq (%a: ptr, %b: ptr, %nb: i64) : i8, cc "c", zeroext
.proc extern @__nim_set_le (%a: ptr, %b: ptr, %nb: i64) : i8, cc "c", zeroext

.proc extern @__nim_exc_push (%frame: ptr) : ptr, cc "c"
.proc extern @__nim_exc_pop () : void, cc "c"
.proc extern @__nim_exc_raise (%exc: ptr) : void, cc "c"
.proc extern @__nim_exc_reraise () : void, cc "c"
.proc extern @__nim_exc_current () : ptr, cc "c"
.proc extern @__nim_exc_is (%ti: ptr) : i8, cc "c", zeroext
.proc extern @__nim_exc_msg (%out: ptr) : void, cc "c"
.proc extern @__nim_exc_enter () : void, cc "c"
.proc extern @__nim_exc_clear () : void, cc "c"
""")
  for pre in ["@malloc", "@calloc", "@free",
              "@memcmp", "@strlen", "@sin", "@cos", "@tan", "@pow",
              "@exp", "@log", "@log10", "@log2", "@atan2", "@fmod", "@__pir_setjmp"]:
    cg.declaredExterns.incl(pre)

proc intBits(pty: string): int =
  case pty
  of "i8": 8
  of "i16": 16
  of "i32": 32
  of "i64": 64
  else: 64

proc cabiExtAttr(l: PirTypeLayout): string =
  if l == nil or l.isAgg: return ""
  if l.pirTy in ["i8", "i16", "i32"]:
    case l.kind
    of ptkSInt: return "signext"
    of ptkUInt, ptkBool, ptkChar, ptkSmallSet: return "zeroext"
    else: return ""
  return ""

proc typedCastOp(val, srcTy: string): string =
  ## Attaches `: <srcTy>` to untyped immediates for PIR v1.0.0 cast instructions.
  if val.len == 0 or val[0] == '%': return val
  if val.startsWith("f16:") or val.startsWith("f32:") or val.startsWith("f64:"):
    return val
  if val == "null":
    return "null: ptr"
  return val & ": " & srcTy

proc coerceScalar(cg: PirCodegen; val: string; fromL, toL: PirTypeLayout): string =
  if toL.kind == ptkVoid: return val
  if toL.kind == ptkBool:
    if fromL.kind == ptkBool: return val
    if fromL.kind == ptkPtr:
      let r = cg.w.fresh("%b")
      cg.w.emitInst(r & " = cmp_ne.ptr " & val & ", null")
      return r
    if fromL.kind == ptkFloat:
      let r = cg.w.fresh("%b")
      cg.w.emitInst(r & " = fcmp_une." & fromL.pirTy & " " & val & ", 0.0")
      return r
    let r = cg.w.fresh("%b")
    cg.w.emitInst(r & " = cmp_ne." & fromL.pirTy & " " & val & ", 0")
    return r
  if fromL.pirTy == toL.pirTy: return val
  if fromL.kind == ptkFloat and toL.kind == ptkFloat:
    let r = cg.w.fresh("%fc")
    let srcOp = typedCastOp(val, fromL.pirTy)
    if toL.pirTy == "f64": cg.w.emitInst(r & " = fpext.f64 " & srcOp)
    else: cg.w.emitInst(r & " = fptrunc.f32 " & srcOp)
    return r
  if fromL.kind == ptkFloat and toL.kind in {ptkSInt, ptkUInt, ptkChar}:
    let r = cg.w.fresh("%fi")
    let op = if toL.isSigned: "fptosi." else: "fptoui."
    cg.w.emitInst(r & " = " & op & toL.pirTy & " " & typedCastOp(val, fromL.pirTy))
    return r
  if fromL.kind in {ptkSInt, ptkUInt, ptkChar, ptkBool} and toL.kind == ptkFloat:
    let r = cg.w.fresh("%if")
    let op = if fromL.isSigned: "sitofp." else: "uitofp."
    cg.w.emitInst(r & " = " & op & toL.pirTy & " " & typedCastOp(val, fromL.pirTy))
    return r
  if fromL.kind == ptkPtr and toL.kind in {ptkSInt, ptkUInt}:
    let pInt = cg.w.ptrIntTy()
    if toL.pirTy in ["i32", "i64"] or toL.pirTy == pInt:
      let r = cg.w.fresh("%pi")
      cg.w.emitInst(r & " = ptrtoint." & toL.pirTy & " " & typedCastOp(val, "ptr"))
      return r
    let p = cg.w.fresh("%pi")
    let r = cg.w.fresh("%pic")
    cg.w.emitInst(p & " = ptrtoint." & pInt & " " & typedCastOp(val, "ptr"))
    cg.w.emitInst(r & " = icvt_u." & toL.pirTy & " " & p)
    return r
  if fromL.kind in {ptkSInt, ptkUInt, ptkChar, ptkBool} and toL.kind == ptkPtr:
    let pInt = cg.w.ptrIntTy()
    var iv = val
    if fromL.pirTy != pInt:
      iv = cg.w.fresh("%ip")
      cg.w.emitInst(iv & " = icvt_u." & pInt & " " & typedCastOp(val, fromL.pirTy))
    let r = cg.w.fresh("%pp")
    cg.w.emitInst(r & " = inttoptr.ptr " & typedCastOp(iv, pInt))
    return r
  # Integer <-> integer / small set (portable icvt_s / icvt_u with typed cast immediates)
  let fb = intBits(fromL.pirTy)
  let tb = intBits(toL.pirTy)
  if fb == tb: return val
  let r = cg.w.fresh("%ic")
  let op = if fromL.isSigned: "icvt_s." else: "icvt_u."
  cg.w.emitInst(r & " = " & op & toL.pirTy & " " & typedCastOp(val, fromL.pirTy))
  return r

proc toI64(cg: PirCodegen; v: PirVal): string =
  let i64L = PirTypeLayout(kind: ptkSInt, pirTy: "i64", size: 8, align: 8, isSigned: true)
  cg.coerceScalar(v.reg, v.layout, i64L)

proc toF64(cg: PirCodegen; v: PirVal): string =
  let f64L = PirTypeLayout(kind: ptkFloat, pirTy: "f64", size: 8, align: 8, isSigned: true)
  cg.coerceScalar(v.reg, v.layout, f64L)

proc toBoolI1(cg: PirCodegen; v: PirVal): string =
  let r = cg.w.fresh("%cond")
  if v.layout.kind == ptkPtr:
    cg.w.emitInst(r & " = cmp_ne.ptr " & v.reg & ", null")
  elif v.layout.kind == ptkFloat:
    cg.w.emitInst(r & " = fcmp_une." & v.layout.pirTy & " " & v.reg & ", 0.0")
  else:
    cg.w.emitInst(r & " = cmp_ne." & v.layout.pirTy & " " & v.reg & ", 0")
  return r

proc emitPtrOffset(cg: PirCodegen; basePtr: string; offset: int; prefix = "%off"): string =
  if offset == 0: return basePtr
  result = cg.w.fresh(prefix)
  cg.w.emitInst(result & " = ptr_add.i64 " & basePtr & ", " & $offset)

proc emitClosurePair(cg: PirCodegen; fnReg, envReg: string; dstPtr = ""): string =
  let dst = if dstPtr.len > 0: dstPtr else: cg.w.allocaBytes(16, 8)
  let ep = cg.emitPtrOffset(dst, 8, "%cep")
  cg.w.emitInst("store.ptr " & fnReg & ", " & dst & ", align 8")
  cg.w.emitInst("store.ptr " & envReg & ", " & ep & ", align 8")
  result = dst

proc emitNullEnvClosure(cg: PirCodegen; fnReg: string; dstPtr = ""): string {.inline.} =
  cg.emitClosurePair(fnReg, "null", dstPtr)

proc emitCheckedMemOp(cg: PirCodegen; op, dst, src, nBytes: string; align: int) =
  let hasBytes = cg.w.fresh("%mhb")
  let lDo = cg.w.fresh("mem_do")
  let lDone = cg.w.fresh("mem_dn")
  cg.w.emitInst(hasBytes & " = cmp_gt_s.i64 " & nBytes & ", 0")
  cg.w.emitTerm("br " & hasBytes & ", " & lDo & ", " & lDone)
  cg.w.emitLabel(lDo)
  cg.w.emitInst(op & " " & dst & ", " & src & ", " & nBytes & ", align " & $max(1, align))
  cg.w.emitFallthrough(lDone)
  cg.w.emitLabel(lDone)

proc emitCheckedMemset(cg: PirCodegen; dst, valByte, nBytes: string; align: int) =
  let hasBytes = cg.w.fresh("%mhb")
  let lDo = cg.w.fresh("mset_do")
  let lDone = cg.w.fresh("mset_dn")
  cg.w.emitInst(hasBytes & " = cmp_gt_s.i64 " & nBytes & ", 0")
  cg.w.emitTerm("br " & hasBytes & ", " & lDo & ", " & lDone)
  cg.w.emitLabel(lDo)
  cg.w.emitInst("memset " & dst & ", " & valByte & ", " & nBytes & ", align " & $max(1, align))
  cg.w.emitFallthrough(lDone)
  cg.w.emitLabel(lDone)

proc emitInitOnce(cg: PirCodegen; guardKey: string; body: proc()) =
  let guardSym = "@__init_" & sanitizeIdent(guardKey)
  cg.w.emitDeclOnce("initguard_" & guardSym,
    ".data " & guardSym & ", align 1\n    .zero 1\n.enddata")
  let ga = cg.w.fresh("%iga")
  let gv = cg.w.fresh("%igv")
  let needInit = cg.w.fresh("%ign")
  let lDo = cg.w.fresh("init_do")
  let lDone = cg.w.fresh("init_dn")
  cg.w.emitInst(ga & " = addr " & guardSym)
  cg.w.emitInst(gv & " = load.i8 " & ga & ", align 1")
  cg.w.emitInst(needInit & " = cmp_eq.i8 " & gv & ", 0")
  cg.w.emitTerm("br " & needInit & ", " & lDo & ", " & lDone)
  cg.w.emitLabel(lDo)
  cg.w.emitInst("store.i8 1, " & ga & ", align 1")
  body()
  cg.w.emitFallthrough(lDone)
  cg.w.emitLabel(lDone)

proc emitSmallSetMask(cg: PirCodegen; idx64: string; setL: PirTypeLayout): tuple[inBounds, mask: string] =
  let i64L = PirTypeLayout(kind: ptkSInt, pirTy: "i64", size: 8, align: 8, isSigned: true)
  var adj = idx64
  if setL.firstOrd != 0:
    adj = cg.w.fresh("%ssi_adj")
    cg.w.emitInst(adj & " = sub.i64 " & idx64 & ", " & $setL.firstOrd)
  let pty = setL.pirTy
  let bits = setL.size * 8
  let inB = cg.w.fresh("%sib")
  let safeI = cg.w.fresh("%ssi")
  cg.w.emitInst(inB & " = cmp_lt_u.i64 " & adj & ", " & $bits)
  cg.w.emitInst(safeI & " = select.i64 " & inB & ", " & adj & ", 0")
  let si = cg.coerceScalar(safeI, i64L, setL)
  let bit0 = cg.w.fresh("%sb0")
  let bit = cg.w.fresh("%sb")
  cg.w.emitInst(bit0 & " = shl." & pty & " 1, " & si)
  cg.w.emitInst(bit & " = select." & pty & " " & inB & ", " & bit0 & ", 0")
  return (inB, bit)

proc emitInitTypeHeaders(cg: PirCodegen; slot: string; l: PirTypeLayout; slotAlign = 0) =
  if l == nil or not l.isAgg or l.nimType == nil: return
  if not cg.tc.hasAnyTypeHeader(l.nimType): return
  let al = if slotAlign > 0: slotAlign else: max(1, l.align)
  case l.kind
  of ptkObject:
    if l.hasTypeHeader:
      let tiSym = cg.tc.getOrEmitTypeInfo(l.nimType)
      let tiReg = cg.w.fresh("%oti")
      cg.w.emitInst(tiReg & " = addr " & tiSym)
      cg.w.emitInst("store.ptr " & tiReg & ", " & slot & ", align " & $min(cg.w.ptrBytes, al))
    proc initRecNode(n: PNode) =
      if n == nil: return
      case n.kind
      of nkRecList:
        for c in n: initRecNode(c)
      of nkSym:
        let fi = l.findField(n.sym, n.sym.name.s)
        if fi >= 0:
          let f = l.fields[fi]
          let fl = cg.tc.getLayout(f.typ)
          if fl.nimType != nil and cg.tc.hasAnyTypeHeader(fl.nimType):
            let fp = cg.emitPtrOffset(slot, f.offset, "%thf")
            cg.emitInitTypeHeaders(fp, fl, min(al, max(1, f.align)))
      of nkRecCase:
        initRecNode(n[0])
      else:
        discard
    proc walkBases(t: PType) =
      let bt = skipNimType(t)
      if bt == nil or bt.kind != tyObject: return
      if bt.len > 0 and bt.baseClass != nil:
        var bc = skipNimType(bt.baseClass)
        if bc != nil and bc.kind in {tyRef, tyPtr} and bc.len > 0:
          bc = skipNimType(bc.last)
        walkBases(bc)
      if bt.n != nil:
        initRecNode(bt.n)
    walkBases(l.nimType)
  of ptkTuple:
    for f in l.fields:
      let fl = cg.tc.getLayout(f.typ)
      if fl.nimType != nil and cg.tc.hasAnyTypeHeader(fl.nimType):
        let fp = cg.emitPtrOffset(slot, f.offset, "%thf")
        cg.emitInitTypeHeaders(fp, fl, min(al, max(1, f.align)))
  of ptkArray:
    if l.arrayLen > 0 and l.elemType != nil and cg.tc.hasAnyTypeHeader(l.elemType):
      let el = cg.tc.getLayout(l.elemType)
      let esz = max(1, el.size)
      let idxSl = cg.w.allocaBytes(8, 8)
      cg.w.emitInst("store.i64 0, " & idxSl & ", align 8")
      let lH = cg.w.fresh("thah")
      let lB = cg.w.fresh("thab")
      let lE = cg.w.fresh("thae")
      cg.w.emitTerm("jmp " & lH)
      cg.w.emitLabel(lH)
      let idx = cg.w.fresh("%thi")
      let cond = cg.w.fresh("%thc")
      cg.w.emitInst(idx & " = load.i64 " & idxSl & ", align 8")
      cg.w.emitInst(cond & " = cmp_lt_s.i64 " & idx & ", " & $l.arrayLen)
      cg.w.emitTerm("br " & cond & ", " & lB & ", " & lE)
      cg.w.emitLabel(lB)
      let off = cg.w.fresh("%tho")
      let ep = cg.w.fresh("%the")
      cg.w.emitInst(off & " = mul.i64 " & idx & ", " & $esz)
      cg.w.emitInst(ep & " = ptr_add.i64 " & slot & ", " & off)
      cg.emitInitTypeHeaders(ep, el, min(al, max(1, el.align)))
      let ni = cg.w.fresh("%thni")
      cg.w.emitInst(ni & " = add.i64 " & idx & ", 1")
      cg.w.emitInst("store.i64 " & ni & ", " & idxSl & ", align 8")
      cg.w.emitTerm("jmp " & lH)
      cg.w.emitLabel(lE)
  else:
    discard

proc emitZeroSlot(cg: PirCodegen; slot: string; l: PirTypeLayout; accessAlign = 0) =
  let al = if accessAlign > 0: accessAlign else: max(1, l.align)
  if not l.isAgg:
    case l.kind
    of ptkVoid: discard
    of ptkPtr: cg.w.emitInst("store.ptr null, " & slot & ", align " & $al)
    of ptkFloat:
      let z = if l.pirTy == "f32": fmtF32Hex(0.0) else: fmtF64Hex(0.0)
      cg.w.emitInst("store." & l.pirTy & " " & z & ", " & slot & ", align " & $al)
    else:
      cg.w.emitInst("store." & l.pirTy & " 0, " & slot & ", align " & $al)
  else:
    cg.w.emitInst("memset " & slot & ", 0, " & $max(1, l.size) & ", align " & $al)
    cg.emitInitTypeHeaders(slot, l, al)

proc emitLoadVal(cg: PirCodegen; addrReg: string; t: PType; l: PirTypeLayout; accessAlign = 0): PirVal =
  if l.kind == ptkVoid:
    return PirVal(reg: "0", typ: t, layout: l)
  if l.isAgg:
    return PirVal(reg: addrReg, typ: t, layout: l)
  let al = if accessAlign > 0: accessAlign else: max(1, l.align)
  let r = cg.w.fresh("%ld")
  cg.w.emitInst(r & " = load." & l.pirTy & " " & addrReg & ", align " & $al)
  return PirVal(reg: r, typ: t, layout: l)

proc getOrQueueDeepCopyProc(cg: PirCodegen; rawType: PType): string =
  let t = skipNimType(rawType)
  let k = typeKey(t)
  if k in cg.deepCopyProcs:
    return cg.deepCopyProcs[k]
  let symName = "@__nim_dc_" & itemKeyStr(k)
  cg.deepCopyProcs[k] = symName
  cg.deepCopyQueue.add((symName: symName, typ: t))
  return symName

proc emitCopyVal(cg: PirCodegen; dstPtr: string; src: PirVal; dstL: PirTypeLayout; dstAlign = 0) =
  if dstL.kind == ptkVoid: return
  let al = if dstAlign > 0: dstAlign else: max(1, dstL.align)
  if not dstL.isAgg:
    let sv = cg.coerceScalar(src.reg, src.layout, dstL)
    cg.w.emitInst("store." & dstL.pirTy & " " & sv & ", " & dstPtr & ", align " & $al)
    return
  case dstL.kind
  of ptkStr:
    if src.layout.kind == ptkPtr:
      # cstring -> string
      cg.w.emitInst("call @__nim_str_from_cstr(" & dstPtr & ", " & src.reg & ")")
    else:
      cg.w.emitInst("call @__nim_str_copy(" & dstPtr & ", " & src.reg & ")")
  of ptkSeq:
    let el = cg.tc.getLayout(dstL.elemType)
    if dstL.nimType != nil and dstL.elemType != nil and cg.tc.needsDeepCopy(dstL.elemType):
      let dcSym = cg.getOrQueueDeepCopyProc(dstL.nimType)
      cg.w.emitInst("call " & dcSym & "(" & dstPtr & ", " & src.reg & ")")
    else:
      cg.w.emitInst("call @__nim_seq_copy(" & dstPtr & ", " & src.reg & ", " & $max(1, el.size) & ")")
  of ptkClosure:
    if src.layout.kind == ptkPtr:
      discard cg.emitNullEnvClosure(src.reg, dstPtr)
    elif src.reg != dstPtr:
      cg.w.emitInst("memmove " & dstPtr & ", " & src.reg & ", 16, align " & $min(al, 8))
  of ptkArray, ptkObject, ptkTuple:
    if src.reg == dstPtr: return
    if dstL.nimType != nil and cg.tc.needsDeepCopy(dstL.nimType):
      let dcSym = cg.getOrQueueDeepCopyProc(dstL.nimType)
      cg.w.emitInst("call " & dcSym & "(" & dstPtr & ", " & src.reg & ")")
    else:
      let cpAl = min(al, max(1, src.layout.align))
      cg.w.emitInst("memmove " & dstPtr & ", " & src.reg & ", " & $max(1, dstL.size) & ", align " & $cpAl)
  else:
    if src.reg != dstPtr:
      let cpAl = min(al, max(1, src.layout.align))
      cg.w.emitInst("memmove " & dstPtr & ", " & src.reg & ", " & $max(1, dstL.size) & ", align " & $cpAl)

proc emitElemLoopCopy(cg: PirCodegen; dstBase, srcBase, cntI64: string; elemTyp: PType; el: PirTypeLayout) =
  ## Copies `cntI64` elements of type `elemTyp` from `srcBase` to `dstBase`,
  ## using deep copy when needed or a guarded `memmove` otherwise.
  let esz = max(1, el.size)
  if elemTyp != nil and cg.tc.needsDeepCopy(elemTyp):
    let idxSl = cg.w.allocaBytes(8, 8)
    cg.w.emitInst("store.i64 0, " & idxSl & ", align 8")
    let lH = cg.w.fresh("dclh")
    let lB = cg.w.fresh("dclb")
    let lE = cg.w.fresh("dcle")
    cg.w.emitTerm("jmp " & lH)
    cg.w.emitLabel(lH)
    let idx = cg.w.fresh("%dci")
    let cond = cg.w.fresh("%dcc")
    cg.w.emitInst(idx & " = load.i64 " & idxSl & ", align 8")
    cg.w.emitInst(cond & " = cmp_lt_s.i64 " & idx & ", " & cntI64)
    cg.w.emitTerm("br " & cond & ", " & lB & ", " & lE)
    cg.w.emitLabel(lB)
    var bOff = idx
    if esz != 1:
      bOff = cg.w.fresh("%dcbo")
      cg.w.emitInst(bOff & " = mul.i64 " & idx & ", " & $esz)
    let sp = cg.w.fresh("%dcsp")
    let dp = cg.w.fresh("%dcdp")
    cg.w.emitInst(sp & " = ptr_add.i64 " & srcBase & ", " & bOff)
    cg.w.emitInst(dp & " = ptr_add.i64 " & dstBase & ", " & bOff)
    let sv = cg.emitLoadVal(sp, elemTyp, el)
    cg.emitCopyVal(dp, sv, el)
    let ni = cg.w.fresh("%dcni")
    cg.w.emitInst(ni & " = add.i64 " & idx & ", 1")
    cg.w.emitInst("store.i64 " & ni & ", " & idxSl & ", align 8")
    cg.w.emitTerm("jmp " & lH)
    cg.w.emitLabel(lE)
  else:
    let nb = cg.w.fresh("%dcnb")
    cg.w.emitInst(nb & " = mul.i64 " & cntI64 & ", " & $esz)
    cg.emitCheckedMemOp("memmove", dstBase, srcBase, nb, max(1, el.align))

proc emitStrLitVal(cg: PirCodegen; s: string; t: PType): PirVal =
  let l = PirTypeLayout(kind: ptkStr, pirTy: "ptr", size: 16, align: 8, isAgg: true)
  let sl = cg.w.allocaBytes(16, 8)
  let pOff = cg.emitPtrOffset(sl, 8, "%sp")
  cg.w.emitInst("store.i64 " & $s.len & ", " & sl & ", align 8")
  if s.len == 0:
    cg.w.emitInst("store.ptr null, " & pOff & ", align 8")
  else:
    let paySym = cg.w.internNimStrPayload(s)
    let payReg = cg.w.fresh("%pay")
    cg.w.emitInst(payReg & " = addr " & paySym)
    cg.w.emitInst("store.ptr " & payReg & ", " & pOff & ", align 8")
  return PirVal(reg: sl, typ: t, layout: l)

proc getOrEmitGlobal(cg: PirCodegen; sym: PSym): string =
  let k = symKey(sym)
  if k in cg.emittedGlobals: return cg.emittedGlobals[k]
  let gsym = if sfImportc in sym.flags or sfExportc in sym.flags:
               pirSym(extCSymName(sym))
             else:
               "@g_" & sanitizeIdent(sym.name.s) & "_" & itemKeyStr(k)
  cg.emittedGlobals[k] = gsym
  let l = cg.tc.getLayout(sym.typ)
  if sfImportc in sym.flags:
    cg.w.emitDeclOnce("glob_" & gsym, ".data extern " & gsym)
  else:
    let exp = if sfExportc in sym.flags: "export " else: ""
    cg.w.emitDeclOnce("glob_" & gsym,
      ".data " & exp & gsym & ", align " & $max(1, l.align) & "\n" &
      "    .zero " & $max(1, l.size) & "\n" &
      ".enddata")
  return gsym

proc queueProc(cg: PirCodegen; sym: PSym) =
  if sym == nil or sym.kind notin {skProc, skFunc, skMethod, skConverter, skIterator}: return
  if sfImportc in sym.flags or sym.magic != mNone: return
  if isRuntimeHookName(sym) and cg.isSystemLikeModule(sym.owner): return
  let k = symKey(sym)
  if k in cg.queuedProcs or k in cg.emittedProcs: return
  if sym.ast == nil or bodyPos >= sym.ast.len or sym.ast[bodyPos].kind == nkEmpty: return
  cg.queuedProcs.incl(k)
  let idg = if cg.curIdgen != nil: cg.curIdgen else: cg.graph.idgen
  cg.procQueue.add(ProcEntry(sym: sym, idgen: idg))

proc declareImportcExtern(cg: PirCodegen; sym: PSym): string =
  let fnSym = cg.symPirName(sym)
  if fnSym in cg.declaredExterns: return fnSym
  cg.declaredExterns.incl(fnSym)
  let t = skipNimType(sym.typ)
  var params: seq[string] = @[]
  var isVarargs = false
  if t != nil and t.kind == tyProc:
    if tfVarargs in t.flags: isVarargs = true
    let retT = t.returnType
    let rl = cg.tc.getLayout(retT)
    if rl.isAgg:
      let retRef = cg.tc.getOrEmitPirType(retT)
      params.add("%sret: retbuf(" & retRef & ") noalias")
    for i in 1..<t.len:
      let pt = t[i]
      let ps = if t.n != nil and i < t.n.len and t.n[i].kind == nkSym: t.n[i].sym else: nil
      let pl = cg.tc.getLayout(pt)
      if pt != nil and pt.kind != tyVar and pl.isAgg:
        let pRef = cg.tc.getOrEmitPirType(pt)
        params.add("%p" & $i & ": byval(" & pRef & ")")
      else:
        let pty = if pl.isAgg or (pt != nil and pt.kind == tyVar): "ptr" elif pl.kind == ptkVoid: "i64" else: pl.pirTy
        let ext = if pty == "ptr" or pl.kind == ptkVoid: "" else: cabiExtAttr(pl)
        var pDecl = "%p" & $i & ": " & pty
        if pty == "ptr" and ps != nil and sfNoalias in ps.flags:
          pDecl.add(" noalias")
        if ext.len > 0:
          pDecl.add(" " & ext)
        params.add(pDecl)
    let rty = if rl.kind == ptkVoid or rl.isAgg: "void" else: rl.pirTy
    let retExt = if rl.kind == ptkVoid or rl.isAgg: "" else: cabiExtAttr(rl)
    let retExtStr = if retExt.len > 0: ", " & retExt else: ""
    let vaStr = if isVarargs: (if params.len > 0: ", ..." else: "...") else: ""
    cg.w.emitDeclOnce("ext_" & fnSym,
      ".proc extern " & fnSym & " (" & params.join(", ") & vaStr & ") : " & rty & ", cc \"c\"" & retExtStr)
  else:
    cg.w.emitDeclOnce("ext_" & fnSym, ".proc extern " & fnSym & " () : void, cc \"c\"")
  return fnSym

proc emitExpr(cg: PirCodegen; n: PNode): PirVal
proc emitStmt(cg: PirCodegen; n: PNode)
proc emitLValue(cg: PirCodegen; n: PNode): tuple[addrReg: string, typ: PType, layout: PirTypeLayout, align: int]

proc emitSliceOpenArray(cg: PirCodegen; baseV: PirVal; lo, hi: string;
                        oaTyp: PType; oaL: PirTypeLayout; forMut = false): PirVal =
  let el = cg.tc.getLayout(oaL.elemType)
  let esz = max(1, el.size)
  let sl = cg.w.allocaBytes(16, 8)
  var srcBase = baseV.reg
  if baseV.layout.kind == ptkSeq:
    srcBase = cg.w.fresh("%oasp")
    cg.w.emitInst(srcBase & " = call @__nim_seq_data(" & baseV.reg & ")")
  elif baseV.layout.kind == ptkStr:
    srcBase = cg.w.fresh("%oasp")
    let strFn = if forMut: "@__nim_str_mut_data" else: "@__nim_str_cstr"
    cg.w.emitInst(srcBase & " = call " & strFn & "(" & baseV.reg & ")")
  elif baseV.layout.kind == ptkOpenArray:
    srcBase = cg.w.fresh("%oasp")
    cg.w.emitInst(srcBase & " = load.ptr " & baseV.reg & ", align 8")
  var adjLo = lo
  if baseV.layout.kind == ptkArray and baseV.layout.firstOrd != 0:
    adjLo = cg.w.fresh("%oalo")
    cg.w.emitInst(adjLo & " = sub.i64 " & lo & ", " & $baseV.layout.firstOrd)
  let bOff = cg.w.fresh("%oabo")
  let dp = cg.w.fresh("%oadp")
  let diff = cg.w.fresh("%oadf")
  let cnt = cg.w.fresh("%oacn")
  let pos = cg.w.fresh("%oaps")
  let clen = cg.w.fresh("%oacl")
  let lp = cg.emitPtrOffset(sl, 8, "%oalp")
  cg.w.emitInst(bOff & " = mul.i64 " & adjLo & ", " & $esz)
  cg.w.emitInst(dp & " = ptr_add.i64 " & srcBase & ", " & bOff)
  cg.w.emitInst(diff & " = sub.i64 " & hi & ", " & lo)
  cg.w.emitInst(cnt & " = add.i64 " & diff & ", 1")
  cg.w.emitInst(pos & " = cmp_gt_s.i64 " & cnt & ", 0")
  cg.w.emitInst(clen & " = select.i64 " & pos & ", " & cnt & ", 0")
  cg.w.emitInst("store.ptr " & dp & ", " & sl & ", align 8")
  cg.w.emitInst("store.i64 " & clen & ", " & lp & ", align 8")
  return PirVal(reg: sl, typ: oaTyp, layout: oaL)

proc makeOpenArray(cg: PirCodegen; n: PNode; elemTyp: PType; forMut = false): PirVal =
  ## Converts array / seq / string / openArray / nkBracket into a 16-byte { data: ptr, len: i64 }.
  let oaL = PirTypeLayout(kind: ptkOpenArray, pirTy: "ptr", size: 16, align: 8, isAgg: true, elemType: elemTyp)
  let sl = cg.w.allocaBytes(16, 8)
  let pLen = cg.emitPtrOffset(sl, 8, "%oal")

  # Unwrap nkHiddenAddr / nkAddr (from `var openArray[T]` args)
  var srcN = n
  while srcN != nil and srcN.kind in {nkHiddenAddr, nkAddr} and srcN.len > 0:
    srcN = srcN[0]
  # Propagate forMut directly into `toOpenArray(str, lo, hi)` if passed to `var openArray[char]`
  if forMut and srcN != nil and srcN.kind in {nkCall, nkCommand, nkHiddenCallConv} and
     srcN.len >= 4 and srcN[0].kind == nkSym and srcN[0].sym.name.s == "toOpenArray" and
     cg.isSystemLikeModule(srcN[0].sym.owner):
    var bN = srcN[1]
    while bN != nil and bN.kind in {nkHiddenAddr, nkAddr} and bN.len > 0:
      bN = bN[0]
    let baseV = cg.emitExpr(bN)
    let lo = cg.toI64(cg.emitExpr(srcN[2]))
    let hi = cg.toI64(cg.emitExpr(srcN[3]))
    return cg.emitSliceOpenArray(baseV, lo, hi, n.typ, oaL, forMut = true)

  var v = cg.emitExpr(srcN)
  # If v is a `var`/`lent` pointer to openArray/array/seq/string, unwrap its layout
  if v.layout.kind == ptkPtr and v.typ != nil and v.typ.kind in {tyVar, tyLent} and v.typ.len > 0:
    let innerT = v.typ.elementType
    let innerL = cg.tc.getLayout(innerT)
    if innerL.kind in {ptkOpenArray, ptkArray, ptkSeq, ptkStr}:
      v = PirVal(reg: v.reg, typ: innerT, layout: innerL)
  case v.layout.kind
  of ptkOpenArray:
    cg.w.emitInst("memmove " & sl & ", " & v.reg & ", 16, align 8")
  of ptkArray:
    cg.w.emitInst("store.ptr " & v.reg & ", " & sl & ", align 8")
    cg.w.emitInst("store.i64 " & $v.layout.arrayLen & ", " & pLen & ", align 8")
  of ptkSeq:
    let dp = cg.w.fresh("%sqd")
    let ln = cg.w.fresh("%sql")
    cg.w.emitInst(dp & " = call @__nim_seq_data(" & v.reg & ")")
    cg.w.emitInst(ln & " = load.i64 " & v.reg & ", align 8")
    cg.w.emitInst("store.ptr " & dp & ", " & sl & ", align 8")
    cg.w.emitInst("store.i64 " & ln & ", " & pLen & ", align 8")
  of ptkStr:
    let dp = cg.w.fresh("%std")
    let ln = cg.w.fresh("%stl")
    let strFn = if forMut: "@__nim_str_mut_data" else: "@__nim_str_cstr"
    cg.w.emitInst(dp & " = call " & strFn & "(" & v.reg & ")")
    cg.w.emitInst(ln & " = load.i64 " & v.reg & ", align 8")
    cg.w.emitInst("store.ptr " & dp & ", " & sl & ", align 8")
    cg.w.emitInst("store.i64 " & ln & ", " & pLen & ", align 8")
  else:
    cg.w.emitInst("store.ptr null, " & sl & ", align 8")
    cg.w.emitInst("store.i64 0, " & pLen & ", align 8")
  return PirVal(reg: sl, typ: n.typ, layout: oaL)

proc emitToStr(cg: PirCodegen; v: PirVal): PirVal =
  let strL = PirTypeLayout(kind: ptkStr, pirTy: "ptr", size: 16, align: 8, isAgg: true)
  if v.layout.kind == ptkStr: return v
  let outSl = cg.w.allocaBytes(16, 8)
  case v.layout.kind
  of ptkBool:
    cg.w.emitInst("call @__nim_bool_to_str(" & outSl & ", " & v.reg & ")")
  of ptkChar:
    cg.w.emitInst("call @__nim_char_to_str(" & outSl & ", " & v.reg & ")")
  of ptkSInt, ptkUInt:
    let fallbackFn = if v.layout.kind == ptkSInt: "@__nim_int_to_str" else: "@__nim_uint_to_str"
    let t = skipNimType(v.typ)
    let iv = cg.toI64(v)
    if t != nil and t.kind == tyEnum and t.n != nil:
      let lDone = cg.w.fresh("edone")
      for i in 0..<t.n.len:
        let es = t.n[i].sym
        let lHit = cg.w.fresh("ehit")
        let lNxt = cg.w.fresh("enxt")
        let c = cg.w.fresh("%ec")
        cg.w.emitInst(c & " = cmp_eq.i64 " & iv & ", " & $es.position)
        cg.w.emitTerm("br " & c & ", " & lHit & ", " & lNxt)
        cg.w.emitLabel(lHit)
        let ename = if es.ast != nil and es.ast.kind in nkStrKinds: es.ast.strVal else: es.name.s
        let sv = cg.emitStrLitVal(ename, nil)
        cg.w.emitInst("call @__nim_str_copy(" & outSl & ", " & sv.reg & ")")
        cg.w.emitTerm("jmp " & lDone)
        cg.w.emitLabel(lNxt)
      cg.w.emitInst("call " & fallbackFn & "(" & outSl & ", " & iv & ")")
      cg.w.emitFallthrough(lDone)
      cg.w.emitLabel(lDone)
    else:
      cg.w.emitInst("call " & fallbackFn & "(" & outSl & ", " & iv & ")")
  of ptkFloat:
    let fv = cg.toF64(v)
    cg.w.emitInst("call @__nim_float_to_str(" & outSl & ", " & fv & ")")
  of ptkPtr:
    cg.w.emitInst("call @__nim_str_from_cstr(" & outSl & ", " & v.reg & ")")
  else:
    cg.w.emitInst("call @__nim_str_from_cstr(" & outSl & ", null)")
  return PirVal(reg: outSl, typ: nil, layout: strL)

proc emitIndexAddr(cg: PirCodegen; baseNode, idxNode: PNode; forMut = false): tuple[addrReg: string, elemTyp: PType, elemL: PirTypeLayout, align: int] =
  let iv = cg.emitExpr(idxNode)
  let i64 = cg.toI64(iv)
  var baseT = skipNimType(baseNode.typ)
  var isDerefPtr = false
  if baseT != nil and baseT.kind in {tyRef, tyPtr} and baseT.len > 0:
    let inner = skipNimType(baseT.last)
    if inner != nil and inner.kind in {tyArray, tySequence, tyString, tyOpenArray, tyUncheckedArray}:
      isDerefPtr = true
      baseT = inner

  let bl = if isDerefPtr: cg.tc.getLayout(baseT) else: cg.tc.getLayout(baseNode.typ)
  var elemT: PType = nil
  var dataPtr = ""
  var baseAlign = max(1, bl.align)
  var adjIdx = i64

  if bl.kind == ptkTuple:
    var basePtr = ""
    if isDerefPtr:
      basePtr = cg.emitExpr(baseNode).reg
    else:
      let blv = cg.emitLValue(baseNode)
      basePtr = blv.addrReg
      baseAlign = blv.align
    var idx = 0
    if idxNode.kind in nkCharLit..nkUInt64Lit: idx = int(idxNode.intVal)
    if idx >= 0 and idx < bl.fields.len:
      let f = bl.fields[idx]
      let fp = cg.emitPtrOffset(basePtr, f.offset, "%tfp")
      let fl = cg.tc.getLayout(f.typ)
      return (fp, f.typ, fl, min(baseAlign, max(1, f.align)))
    return (basePtr, nil, PirTypeLayout(kind: ptkSInt, pirTy: "i64", size: 8, align: 8, isSigned: true), 8)

  if bl.kind == ptkStr:
    dataPtr = cg.w.fresh("%sdp")
    if forMut:
      let blv = if isDerefPtr: cg.emitExpr(baseNode).reg else: cg.emitLValue(baseNode).addrReg
      cg.w.emitInst(dataPtr & " = call @__nim_str_mut_data(" & blv & ")")
    else:
      let bv = cg.emitExpr(baseNode)
      cg.w.emitInst(dataPtr & " = call @__nim_str_cstr(" & bv.reg & ")")
    let ep = cg.w.fresh("%sep")
    cg.w.emitInst(ep & " = ptr_add.i64 " & dataPtr & ", " & adjIdx)
    let chL = PirTypeLayout(kind: ptkChar, pirTy: "i8", size: 1, align: 1)
    return (ep, nil, chL, 1)

  if bl.kind == ptkSeq:
    let bv = cg.emitExpr(baseNode)
    elemT = bl.elemType
    dataPtr = cg.w.fresh("%qdp")
    cg.w.emitInst(dataPtr & " = call @__nim_seq_data(" & bv.reg & ")")
    baseAlign = max(1, cg.tc.getLayout(elemT).align)
  elif bl.kind == ptkOpenArray:
    let bv = cg.emitExpr(baseNode)
    elemT = bl.elemType
    dataPtr = cg.w.fresh("%odp")
    cg.w.emitInst(dataPtr & " = load.ptr " & bv.reg & ", align 8")
    baseAlign = max(1, cg.tc.getLayout(elemT).align)
  elif bl.kind == ptkArray:
    if isDerefPtr:
      dataPtr = cg.emitExpr(baseNode).reg
    else:
      let blv = cg.emitLValue(baseNode)
      dataPtr = blv.addrReg
      baseAlign = blv.align
    elemT = bl.elemType
    if bl.firstOrd != 0:
      adjIdx = cg.w.fresh("%aidx")
      cg.w.emitInst(adjIdx & " = sub.i64 " & i64 & ", " & $bl.firstOrd)
  elif bl.kind == ptkPtr:
    # ptr UncheckedArray[T] or cstring
    let bv = cg.emitExpr(baseNode)
    dataPtr = bv.reg
    if baseT != nil and baseT.kind == tyUncheckedArray and baseT.len > 0:
      elemT = baseT.elementType
      baseAlign = max(1, cg.tc.getLayout(elemT).align)
    elif baseT != nil and baseT.kind == tyCstring:
      let ep = cg.w.fresh("%cep")
      cg.w.emitInst(ep & " = ptr_add.i64 " & dataPtr & ", " & adjIdx)
      let chL = PirTypeLayout(kind: ptkChar, pirTy: "i8", size: 1, align: 1)
      return (ep, nil, chL, 1)
    else:
      elemT = bl.elemType
      baseAlign = max(1, cg.tc.getLayout(elemT).align)
  else:
    let blv = cg.emitLValue(baseNode)
    dataPtr = blv.addrReg
    baseAlign = blv.align

  let el = cg.tc.getLayout(elemT)
  let esz = max(1, el.size)
  var byteOff = adjIdx
  if esz != 1:
    byteOff = cg.w.fresh("%boff")
    cg.w.emitInst(byteOff & " = mul.i64 " & adjIdx & ", " & $esz)
  let ep = cg.w.fresh("%ep")
  cg.w.emitInst(ep & " = ptr_add.i64 " & dataPtr & ", " & byteOff)
  return (ep, elemT, el, min(baseAlign, max(1, el.align)))

proc constValNode(s: PSym): PNode {.inline.} =
  if s == nil or s.ast == nil: return nil
  if s.ast.kind == nkConstDef and s.ast.len >= 3:
    return s.ast[2]
  return s.ast

proc emitConstAddr(cg: PirCodegen; s: PSym): string =
  let gsym = cg.getOrEmitGlobal(s)
  let r = cg.w.fresh("%ga")
  cg.w.emitInst(r & " = addr " & gsym)
  let k = symKey(s)
  let cval = constValNode(s)
  if k notin cg.initializedGlobalConsts and cval != nil and cval.kind != nkEmpty:
    let l = cg.tc.getLayout(s.typ)
    cg.emitInitOnce(gsym, proc() =
      let iv = cg.emitExpr(cval)
      cg.emitCopyVal(r, iv, l)
    )
  return r

proc emitLValue(cg: PirCodegen; n: PNode): tuple[addrReg: string, typ: PType, layout: PirTypeLayout, align: int] =
  case n.kind
  of nkSym:
    let s = n.sym
    let k = symKey(s)
    if k in cg.locals:
      let lv = cg.locals[k]
      return (lv.slot, lv.typ, lv.layout, max(1, lv.layout.align))
    if s.kind == skResult and cg.curResultSlot.len > 0:
      return (cg.curResultSlot, s.typ, cg.curResultLayout, max(1, cg.curResultLayout.align))
    if s.kind == skConst:
      let l = cg.tc.getLayout(s.typ)
      let r = cg.emitConstAddr(s)
      return (r, s.typ, l, max(1, l.align))
    if s.kind in {skVar, skLet, skForVar, skTemp}:
      let gsym = cg.getOrEmitGlobal(s)
      let r = cg.w.fresh("%ga")
      cg.w.emitInst(r & " = addr " & gsym)
      let l = cg.tc.getLayout(s.typ)
      return (r, s.typ, l, max(1, l.align))
    let l = cg.tc.getLayout(n.typ)
    let sl = cg.w.allocaBytes(max(1, l.size), max(1, l.align))
    return (sl, n.typ, l, max(1, l.align))

  of nkDotExpr, nkCheckedFieldExpr:
    let dot = if n.kind == nkCheckedFieldExpr: n[0] else: n
    let baseN = dot[0]
    let fldN = dot[1]
    var baseT = skipNimType(baseN.typ)
    var basePtr = ""
    var baseAlign = 0
    if baseT != nil and baseT.kind in {tyRef, tyPtr}:
      basePtr = cg.emitExpr(baseN).reg
      if baseT.len > 0: baseT = skipNimType(baseT.last)
      baseAlign = max(1, cg.tc.getLayout(baseT).align)
    else:
      let blv = cg.emitLValue(baseN)
      basePtr = blv.addrReg
      baseAlign = blv.align
    let bl = cg.tc.getLayout(baseT)
    if bl.isPacked:
      baseAlign = 1
    let fsym = if fldN.kind == nkSym: fldN.sym else: nil
    let fname = if fsym != nil: fsym.name.s elif fldN.kind == nkIdent: fldN.ident.s else: ""
    let fi = bl.findField(fsym, fname)
    if fi >= 0:
      let f = bl.fields[fi]
      let fp = cg.emitPtrOffset(basePtr, f.offset, "%fld")
      let ft = if n.typ != nil: n.typ else: f.typ
      let fl = cg.tc.getLayout(ft)
      let fa = min(baseAlign, min(max(1, f.align), max(1, fl.align)))
      return (fp, ft, fl, max(1, fa))
    let fl = cg.tc.getLayout(n.typ)
    return (basePtr, n.typ, fl, min(baseAlign, max(1, fl.align)))

  of nkBracketExpr:
    let res = cg.emitIndexAddr(n[0], n[1], forMut = true)
    let ft = if n.typ != nil: n.typ else: res.elemTyp
    let fl = if n.typ != nil: cg.tc.getLayout(n.typ) else: res.elemL
    return (res.addrReg, ft, fl, min(res.align, max(1, fl.align)))

  of nkDerefExpr, nkHiddenDeref:
    let pv = cg.emitExpr(n[0])
    let l = cg.tc.getLayout(n.typ)
    return (pv.reg, n.typ, l, max(1, l.align))

  of nkHiddenAddr, nkAddr:
    return cg.emitLValue(n[0])

  of nkObjUpConv, nkObjDownConv, nkConv, nkHiddenSubConv, nkHiddenStdConv:
    let inner = cg.emitLValue(n[0])
    let l = cg.tc.getLayout(n.typ)
    return (inner.addrReg, n.typ, l, min(inner.align, max(1, l.align)))

  of nkStmtListExpr:
    for i in 0..<(n.len - 1): cg.emitStmt(n[i])
    return cg.emitLValue(n[^1])

  else:
    let v = cg.emitExpr(n)
    if v.layout.isAgg:
      return (v.reg, v.typ, v.layout, max(1, v.layout.align))
    let sl = cg.w.allocaBytes(max(1, v.layout.size), max(1, v.layout.align))
    cg.emitCopyVal(sl, v, v.layout)
    return (sl, v.typ, v.layout, max(1, v.layout.align))

proc emitSetOp(cg: PirCodegen; op: TMagic; aNode, bNode: PNode; resTyp: PType): PirVal =
  let resL = cg.tc.getLayout(resTyp)
  let va = cg.emitExpr(aNode)
  let vb = cg.emitExpr(bNode)
  if va.layout.kind == ptkSmallSet:
    let pty = va.layout.pirTy
    let r = cg.w.fresh("%sr")
    case op
    of mPlusSet:    cg.w.emitInst(r & " = or." & pty & " " & va.reg & ", " & vb.reg)
    of mMulSet:     cg.w.emitInst(r & " = and." & pty & " " & va.reg & ", " & vb.reg)
    of mXorSet: cg.w.emitInst(r & " = xor." & pty & " " & va.reg & ", " & vb.reg)
    of mMinusSet:
      let nb = cg.w.fresh("%nb")
      cg.w.emitInst(nb & " = not." & pty & " " & vb.reg)
      cg.w.emitInst(r & " = and." & pty & " " & va.reg & ", " & nb)
    of mEqSet:
      let c = cg.w.fresh("%sc")
      cg.w.emitInst(c & " = cmp_eq." & pty & " " & va.reg & ", " & vb.reg)
      return PirVal(reg: c, typ: resTyp, layout: PirTypeLayout(kind: ptkBool, pirTy: "i8", size: 1, align: 1))
    of mLeSet:
      let nb = cg.w.fresh("%nb")
      let df = cg.w.fresh("%df")
      let c  = cg.w.fresh("%sc")
      cg.w.emitInst(nb & " = not." & pty & " " & vb.reg)
      cg.w.emitInst(df & " = and." & pty & " " & va.reg & ", " & nb)
      cg.w.emitInst(c & " = cmp_eq." & pty & " " & df & ", 0")
      return PirVal(reg: c, typ: resTyp, layout: PirTypeLayout(kind: ptkBool, pirTy: "i8", size: 1, align: 1))
    of mLtSet:
      let nb = cg.w.fresh("%nb")
      let df = cg.w.fresh("%df")
      let c1 = cg.w.fresh("%sc1")
      let c2 = cg.w.fresh("%sc2")
      let c  = cg.w.fresh("%sc")
      cg.w.emitInst(nb & " = not." & pty & " " & vb.reg)
      cg.w.emitInst(df & " = and." & pty & " " & va.reg & ", " & nb)
      cg.w.emitInst(c1 & " = cmp_eq." & pty & " " & df & ", 0")
      cg.w.emitInst(c2 & " = cmp_ne." & pty & " " & va.reg & ", " & vb.reg)
      cg.w.emitInst(c & " = and.i8 " & c1 & ", " & c2)
      return PirVal(reg: c, typ: resTyp, layout: PirTypeLayout(kind: ptkBool, pirTy: "i8", size: 1, align: 1))
    else:
      return va
    return PirVal(reg: r, typ: resTyp, layout: resL)
  else:
    let nb = va.layout.size
    if op in {mEqSet, mLeSet, mLtSet}:
      let r = cg.w.fresh("%lsc")
      if op == mEqSet:
        cg.w.emitInst(r & " = call @__nim_set_eq(" & va.reg & ", " & vb.reg & ", " & $nb & ")")
      elif op == mLeSet:
        cg.w.emitInst(r & " = call @__nim_set_le(" & va.reg & ", " & vb.reg & ", " & $nb & ")")
      else:
        let le = cg.w.fresh("%sle")
        let eq = cg.w.fresh("%seq")
        let ne = cg.w.fresh("%sne")
        cg.w.emitInst(le & " = call @__nim_set_le(" & va.reg & ", " & vb.reg & ", " & $nb & ")")
        cg.w.emitInst(eq & " = call @__nim_set_eq(" & va.reg & ", " & vb.reg & ", " & $nb & ")")
        cg.w.emitInst(ne & " = xor.i8 " & eq & ", 1")
        cg.w.emitInst(r & " = and.i8 " & le & ", " & ne)
      return PirVal(reg: r, typ: resTyp, layout: PirTypeLayout(kind: ptkBool, pirTy: "i8", size: 1, align: 1))
    let dst = cg.w.allocaBytes(nb, 8)
    let fn = case op
             of mPlusSet: "@__nim_set_union"
             of mMulSet: "@__nim_set_inter"
             of mMinusSet: "@__nim_set_diff"
             else: "@__nim_set_symdiff"
    cg.w.emitInst("call " & fn & "(" & dst & ", " & va.reg & ", " & vb.reg & ", " & $nb & ")")
    return PirVal(reg: dst, typ: resTyp, layout: resL)

proc emitMagicCall(cg: PirCodegen; sym: PSym; n: PNode): PirVal =
  let mg = sym.magic
  let resL = cg.tc.getLayout(n.typ)
  let boolL = PirTypeLayout(kind: ptkBool, pirTy: "i8", size: 1, align: 1)
  let i64L  = PirTypeLayout(kind: ptkSInt, pirTy: "i64", size: 8, align: 8, isSigned: true)
  let strL  = PirTypeLayout(kind: ptkStr,  pirTy: "ptr", size: 16, align: 8, isAgg: true)

  case mg
  of mEcho:
    # Evaluate ALL arguments before printing (Nim evaluates echo args left-to-right first)
    var vals: seq[PirVal] = @[]
    for i in 1..<n.len:
      var arg = n[i]
      while arg != nil and arg.kind in {nkHiddenStdConv, nkHiddenSubConv} and arg.len >= 2 and arg[1].kind == nkBracket:
        arg = arg[1]
      if arg.kind == nkBracket:
        for item in arg:
          let v = cg.emitExpr(item)
          vals.add(cg.emitToStr(v))
      else:
        let v = cg.emitExpr(arg)
        vals.add(cg.emitToStr(v))
    for sv in vals:
      cg.w.emitInst("call @__nim_echo_str(" & sv.reg & ")")
    cg.w.emitInst("call @__nim_echo_nl()")
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mAddI, mSubI, mMulI, mDivI, mModI, mAddU, mSubU, mMulU, mDivU, mModU,
     mBitandI, mBitorI, mBitxorI, mShlI, mShrI, mAshrI:
    let va = cg.emitExpr(n[1])
    let vb = cg.emitExpr(n[2])
    let a = cg.coerceScalar(va.reg, va.layout, resL)
    let b = cg.coerceScalar(vb.reg, vb.layout, resL)
    let r = cg.w.fresh("%t")
    let opc = case mg
      of mAddI, mAddU: "add"
      of mSubI, mSubU: "sub"
      of mMulI, mMulU: "mul"
      of mDivI: "div_s"
      of mModI: "rem_s"
      of mDivU: "div_u"
      of mModU: "rem_u"
      of mBitandI: "and"
      of mBitorI: "or"
      of mBitxorI: "xor"
      of mShlI: "shl"
      of mShrI: "shr"
      of mAshrI: "sar"
      else: "add"
    cg.w.emitInst(r & " = " & opc & "." & resL.pirTy & " " & a & ", " & b)
    return PirVal(reg: r, typ: n.typ, layout: resL)

  of mAddF64, mSubF64, mMulF64, mDivF64:
    let va = cg.emitExpr(n[1])
    let vb = cg.emitExpr(n[2])
    let a = cg.coerceScalar(va.reg, va.layout, resL)
    let b = cg.coerceScalar(vb.reg, vb.layout, resL)
    let r = cg.w.fresh("%ft")
    let opc = case mg
      of mAddF64: "fadd"
      of mSubF64: "fsub"
      of mMulF64: "fmul"
      else: "fdiv"
    cg.w.emitInst(r & " = " & opc & "." & resL.pirTy & " " & a & ", " & b)
    return PirVal(reg: r, typ: n.typ, layout: resL)

  of mUnaryMinusI, mUnaryMinusI64:
    let va = cg.emitExpr(n[1])
    let a = cg.coerceScalar(va.reg, va.layout, resL)
    let r = cg.w.fresh("%neg")
    cg.w.emitInst(r & " = sub." & resL.pirTy & " 0, " & a)
    return PirVal(reg: r, typ: n.typ, layout: resL)

  of mUnaryMinusF64:
    let va = cg.emitExpr(n[1])
    let a = cg.coerceScalar(va.reg, va.layout, resL)
    let r = cg.w.fresh("%fneg")
    cg.w.emitInst(r & " = fneg." & resL.pirTy & " " & a)
    return PirVal(reg: r, typ: n.typ, layout: resL)

  of mUnaryPlusI, mUnaryPlusF64:
    let va = cg.emitExpr(n[1])
    return PirVal(reg: cg.coerceScalar(va.reg, va.layout, resL), typ: n.typ, layout: resL)

  of mBitnotI:
    let va = cg.emitExpr(n[1])
    let a = cg.coerceScalar(va.reg, va.layout, resL)
    let r = cg.w.fresh("%bnot")
    cg.w.emitInst(r & " = not." & resL.pirTy & " " & a)
    return PirVal(reg: r, typ: n.typ, layout: resL)

  of mAbsI:
    let va = cg.emitExpr(n[1])
    let a = cg.coerceScalar(va.reg, va.layout, resL)
    let r = cg.w.fresh("%abs")
    cg.w.emitInst(r & " = abs." & resL.pirTy & " " & a)
    return PirVal(reg: r, typ: n.typ, layout: resL)

  of mNot:
    let va = cg.emitExpr(n[1])
    let b1 = cg.toBoolI1(va)
    let r  = cg.w.fresh("%not")
    cg.w.emitInst(r & " = xor.i8 " & b1 & ", 1")
    return PirVal(reg: r, typ: n.typ, layout: boolL)

  of mXor:
    let va = cg.emitExpr(n[1])
    let vb = cg.emitExpr(n[2])
    let b1 = cg.toBoolI1(va)
    let b2 = cg.toBoolI1(vb)
    let r  = cg.w.fresh("%xor")
    cg.w.emitInst(r & " = xor.i8 " & b1 & ", " & b2)
    return PirVal(reg: r, typ: n.typ, layout: boolL)

  of mAnd:
    # Short-circuiting `and`
    let sl = cg.w.allocaBytes(1, 1)
    let lRhs = cg.w.fresh("and_rhs")
    let lFls = cg.w.fresh("and_fls")
    let lEnd = cg.w.fresh("and_end")
    let va = cg.emitExpr(n[1])
    let b1 = cg.toBoolI1(va)
    cg.w.emitTerm("br " & b1 & ", " & lRhs & ", " & lFls)
    cg.w.emitLabel(lFls)
    cg.w.emitInst("store.i8 0, " & sl & ", align 1")
    cg.w.emitTerm("jmp " & lEnd)
    cg.w.emitLabel(lRhs)
    let vb = cg.emitExpr(n[2])
    let b2 = cg.toBoolI1(vb)
    cg.w.emitInst("store.i8 " & b2 & ", " & sl & ", align 1")
    cg.w.emitFallthrough(lEnd)
    cg.w.emitLabel(lEnd)
    let r = cg.w.fresh("%andv")
    cg.w.emitInst(r & " = load.i8 " & sl & ", align 1")
    return PirVal(reg: r, typ: n.typ, layout: boolL)

  of mOr:
    # Short-circuiting `or`
    let sl = cg.w.allocaBytes(1, 1)
    let lTru = cg.w.fresh("or_tru")
    let lRhs = cg.w.fresh("or_rhs")
    let lEnd = cg.w.fresh("or_end")
    let va = cg.emitExpr(n[1])
    let b1 = cg.toBoolI1(va)
    cg.w.emitTerm("br " & b1 & ", " & lTru & ", " & lRhs)
    cg.w.emitLabel(lTru)
    cg.w.emitInst("store.i8 1, " & sl & ", align 1")
    cg.w.emitTerm("jmp " & lEnd)
    cg.w.emitLabel(lRhs)
    let vb = cg.emitExpr(n[2])
    let b2 = cg.toBoolI1(vb)
    cg.w.emitInst("store.i8 " & b2 & ", " & sl & ", align 1")
    cg.w.emitFallthrough(lEnd)
    cg.w.emitLabel(lEnd)
    let r = cg.w.fresh("%orv")
    cg.w.emitInst(r & " = load.i8 " & sl & ", align 1")
    return PirVal(reg: r, typ: n.typ, layout: boolL)

  of mEqI, mLeI, mLtI, mLeU, mLtU, mEqB, mLeB, mLtB, mEqCh, mLeCh, mLtCh,
     mEqEnum, mLeEnum, mLtEnum, mEqRef, mLePtr, mLtPtr, mEqProc, mEqCString:
    let va = cg.emitExpr(n[1])
    let vb = cg.emitExpr(n[2])
    if va.layout.kind == ptkClosure or vb.layout.kind == ptkClosure:
      proc extractClosurePair(cg: PirCodegen; v: PirVal): tuple[fnReg, envReg: string] =
        if v.layout.kind != ptkClosure:
          return (v.reg, "null")
        if v.reg == "null":
          return ("null", "null")
        let fnSl = cg.w.allocaBytes(8, 8)
        let evSl = cg.w.allocaBytes(8, 8)
        cg.w.emitInst("store.ptr null, " & fnSl & ", align 8")
        cg.w.emitInst("store.ptr null, " & evSl & ", align 8")
        let isN = cg.w.fresh("%cn")
        let lNn = cg.w.fresh("cnn")
        let lDn = cg.w.fresh("cdn")
        cg.w.emitInst(isN & " = cmp_eq.ptr " & v.reg & ", null")
        cg.w.emitTerm("br " & isN & ", " & lDn & ", " & lNn)
        cg.w.emitLabel(lNn)
        let fp = cg.w.fresh("%cfp")
        let ep = cg.w.fresh("%cep")
        let ev = cg.w.fresh("%cev")
        cg.w.emitInst(fp & " = load.ptr " & v.reg & ", align 8")
        cg.w.emitInst(ep & " = ptr_add.i64 " & v.reg & ", 8")
        cg.w.emitInst(ev & " = load.ptr " & ep & ", align 8")
        cg.w.emitInst("store.ptr " & fp & ", " & fnSl & ", align 8")
        cg.w.emitInst("store.ptr " & ev & ", " & evSl & ", align 8")
        cg.w.emitFallthrough(lDn)
        cg.w.emitLabel(lDn)
        let rFn = cg.w.fresh("%rfn")
        let rEv = cg.w.fresh("%rev")
        cg.w.emitInst(rFn & " = load.ptr " & fnSl & ", align 8")
        cg.w.emitInst(rEv & " = load.ptr " & evSl & ", align 8")
        return (rFn, rEv)
      let pa = extractClosurePair(cg, va)
      let pb = extractClosurePair(cg, vb)
      let cf = cg.w.fresh("%ccf")
      let ce = cg.w.fresh("%cce")
      let c  = cg.w.fresh("%cc")
      cg.w.emitInst(cf & " = cmp_eq.ptr " & pa.fnReg & ", " & pb.fnReg)
      cg.w.emitInst(ce & " = cmp_eq.ptr " & pa.envReg & ", " & pb.envReg)
      cg.w.emitInst(c & " = and.i8 " & cf & ", " & ce)
      return PirVal(reg: c, typ: n.typ, layout: boolL)
    if mg == mEqCString:
      let r = cg.w.fresh("%cse")
      cg.w.emitInst(r & " = call @__nim_cstr_eq(" & va.reg & ", " & vb.reg & ")")
      return PirVal(reg: r, typ: n.typ, layout: boolL)
    let cmpL = if va.layout.kind == ptkPtr or vb.layout.kind == ptkPtr:
                 PirTypeLayout(kind: ptkPtr, pirTy: "ptr", size: cg.w.ptrBytes, align: cg.w.ptrBytes)
               elif intBits(va.layout.pirTy) >= intBits(vb.layout.pirTy): va.layout
               else: vb.layout
    let a = cg.coerceScalar(va.reg, va.layout, cmpL)
    let b = cg.coerceScalar(vb.reg, vb.layout, cmpL)
    let isUns = mg in {mLeU, mLtU, mLeB, mLtB, mLeCh, mLtCh, mLePtr, mLtPtr} or not cmpL.isSigned
    let opc = case mg
      of mEqI, mEqB, mEqCh, mEqEnum, mEqRef, mEqProc: "cmp_eq"
      of mLeI, mLeEnum: (if isUns: "cmp_le_u" else: "cmp_le_s")
      of mLtI, mLtEnum: (if isUns: "cmp_lt_u" else: "cmp_lt_s")
      of mLeU, mLeB, mLeCh, mLePtr: "cmp_le_u"
      of mLtU, mLtB, mLtCh, mLtPtr: "cmp_lt_u"
      else: "cmp_eq"
    let c = cg.w.fresh("%cmp")
    cg.w.emitInst(c & " = " & opc & "." & cmpL.pirTy & " " & a & ", " & b)
    return PirVal(reg: c, typ: n.typ, layout: boolL)

  of mEqF64, mLeF64, mLtF64:
    let va = cg.emitExpr(n[1])
    let vb = cg.emitExpr(n[2])
    let cmpL = if va.layout.pirTy == "f64" or vb.layout.pirTy == "f64":
                 PirTypeLayout(kind: ptkFloat, pirTy: "f64", size: 8, align: 8, isSigned: true)
               else: va.layout
    let a = cg.coerceScalar(va.reg, va.layout, cmpL)
    let b = cg.coerceScalar(vb.reg, vb.layout, cmpL)
    let opc = case mg
      of mEqF64: "fcmp_oeq"
      of mLeF64: "fcmp_ole"
      else: "fcmp_olt"
    let c = cg.w.fresh("%fcmp")
    cg.w.emitInst(c & " = " & opc & "." & cmpL.pirTy & " " & a & ", " & b)
    return PirVal(reg: c, typ: n.typ, layout: boolL)

  of mEqStr, mLeStr, mLtStr:
    let va = cg.emitExpr(n[1])
    let vb = cg.emitExpr(n[2])
    if mg == mEqStr:
      let r = cg.w.fresh("%seq")
      cg.w.emitInst(r & " = call @__nim_str_eq(" & va.reg & ", " & vb.reg & ")")
      return PirVal(reg: r, typ: n.typ, layout: boolL)
    let cm = cg.w.fresh("%scm")
    let c  = cg.w.fresh("%sc")
    cg.w.emitInst(cm & " = call @__nim_str_cmp(" & va.reg & ", " & vb.reg & ")")
    let opc = if mg == mLeStr: "cmp_le_s.i32" else: "cmp_lt_s.i32"
    cg.w.emitInst(c & " = " & opc & " " & cm & ", 0")
    return PirVal(reg: c, typ: n.typ, layout: boolL)

  of mInc, mDec:
    let lv = cg.emitLValue(n[1])
    let cur = cg.emitLoadVal(lv.addrReg, lv.typ, lv.layout, lv.align)
    let step = if n.len >= 3: cg.coerceScalar(cg.emitExpr(n[2]).reg, cg.tc.getLayout(n[2].typ), lv.layout) else: "1"
    let r = cg.w.fresh("%id")
    let op = if mg == mInc: "add." else: "sub."
    cg.w.emitInst(r & " = " & op & lv.layout.pirTy & " " & cur.reg & ", " & step)
    cg.w.emitInst("store." & lv.layout.pirTy & " " & r & ", " & lv.addrReg & ", align " & $lv.align)
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mOrd, mChr:
    let va = cg.emitExpr(n[1])
    return PirVal(reg: cg.coerceScalar(va.reg, va.layout, resL), typ: n.typ, layout: resL)

  of mLengthStr, mLengthSeq, mLengthOpenArray, mLengthArray:
    let argL = cg.tc.getLayout(n[1].typ)
    if argL.kind == ptkArray:
      return PirVal(reg: $argL.arrayLen, typ: n.typ, layout: resL)
    let va = cg.emitExpr(n[1])
    if va.layout.kind == ptkOpenArray:
      let lp = cg.w.fresh("%olp")
      let lv = cg.w.fresh("%olv")
      cg.w.emitInst(lp & " = ptr_add.i64 " & va.reg & ", 8")
      cg.w.emitInst(lv & " = load.i64 " & lp & ", align 8")
      return PirVal(reg: cg.coerceScalar(lv, i64L, resL), typ: n.typ, layout: resL)
    elif va.layout.kind in {ptkStr, ptkSeq}:
      let lv = cg.w.fresh("%lv")
      cg.w.emitInst(lv & " = load.i64 " & va.reg & ", align 8")
      return PirVal(reg: cg.coerceScalar(lv, i64L, resL), typ: n.typ, layout: resL)
    elif va.layout.kind == ptkPtr:
      # cstring len
      let lv = cg.w.fresh("%clv")
      cg.w.emitInst(lv & " = call @strlen(" & va.reg & ")")
      return PirVal(reg: cg.coerceScalar(lv, i64L, resL), typ: n.typ, layout: resL)
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mHigh:
    let argT = skipNimType(n[1].typ)
    if argT != nil and argT.kind == tyTypeDesc and argT.len > 0:
      let hi = toInt64(lastOrd(cg.graph.config, argT[0]))
      return PirVal(reg: $hi, typ: n.typ, layout: resL)
    let argL = cg.tc.getLayout(n[1].typ)
    if argL.kind == ptkArray:
      let hi = argL.firstOrd + int64(argL.arrayLen) - 1
      return PirVal(reg: $hi, typ: n.typ, layout: resL)
    if argL.kind in {ptkStr, ptkSeq, ptkOpenArray}:
      let va = cg.emitExpr(n[1])
      var lv = ""
      if va.layout.kind == ptkOpenArray:
        let lp = cg.w.fresh("%hlp")
        lv = cg.w.fresh("%hlv")
        cg.w.emitInst(lp & " = ptr_add.i64 " & va.reg & ", 8")
        cg.w.emitInst(lv & " = load.i64 " & lp & ", align 8")
      else:
        lv = cg.w.fresh("%hlv")
        cg.w.emitInst(lv & " = load.i64 " & va.reg & ", align 8")
      let hv = cg.w.fresh("%hi")
      cg.w.emitInst(hv & " = sub.i64 " & lv & ", 1")
      return PirVal(reg: cg.coerceScalar(hv, i64L, resL), typ: n.typ, layout: resL)
    let hi = toInt64(lastOrd(cg.graph.config, n[1].typ))
    return PirVal(reg: $hi, typ: n.typ, layout: resL)

  of mLow:
    let argT = skipNimType(n[1].typ)
    if argT != nil and argT.kind == tyTypeDesc and argT.len > 0:
      let lo = toInt64(firstOrd(cg.graph.config, argT[0]))
      return PirVal(reg: $lo, typ: n.typ, layout: resL)
    let argL = cg.tc.getLayout(n[1].typ)
    if argL.kind == ptkArray:
      return PirVal(reg: $argL.firstOrd, typ: n.typ, layout: resL)
    if argL.kind in {ptkStr, ptkSeq, ptkOpenArray}:
      return PirVal(reg: "0", typ: n.typ, layout: resL)
    let lo = toInt64(firstOrd(cg.graph.config, n[1].typ))
    return PirVal(reg: $lo, typ: n.typ, layout: resL)

  of mSizeOf:
    var t = n[1].typ
    if t != nil and t.kind == tyTypeDesc and t.len > 0: t = t[0]
    let l = cg.tc.getLayout(t)
    return PirVal(reg: $l.size, typ: n.typ, layout: resL)

  of mAlignOf:
    var t = n[1].typ
    if t != nil and t.kind == tyTypeDesc and t.len > 0: t = t[0]
    let l = cg.tc.getLayout(t)
    return PirVal(reg: $l.align, typ: n.typ, layout: resL)

  of mNew, mNewFinalize:
    let lv = cg.emitLValue(n[1])
    var objT = skipNimType(lv.typ)
    if objT != nil and objT.kind in {tyRef, tyPtr} and objT.len > 0:
      objT = skipNimType(objT.last)
    let ol = cg.tc.getLayout(objT)
    var tiReg = "null"
    if ol.hasTypeHeader:
      let tiSym = cg.tc.getOrEmitTypeInfo(objT)
      tiReg = cg.w.fresh("%ti")
      cg.w.emitInst(tiReg & " = addr " & tiSym)
    let p = cg.w.fresh("%obj")
    cg.w.emitInst(p & " = call @__nim_new_obj(" & $max(1, ol.size) & ", " & tiReg & ")")
    cg.w.emitInst("store.ptr " & p & ", " & lv.addrReg & ", align " & $cg.w.ptrBytes)
    return PirVal(reg: p, typ: n.typ, layout: resL)

  of mNewString:
    let lenV = cg.toI64(cg.emitExpr(n[1]))
    let sl = cg.w.allocaBytes(16, 8)
    cg.w.emitInst("call @__nim_str_new(" & sl & ", " & lenV & ")")
    return PirVal(reg: sl, typ: n.typ, layout: strL)

  of mNewStringOfCap:
    let capV = cg.toI64(cg.emitExpr(n[1]))
    let sl = cg.w.allocaBytes(16, 8)
    cg.w.emitInst("call @__nim_str_new_cap(" & sl & ", " & capV & ")")
    return PirVal(reg: sl, typ: n.typ, layout: strL)

  of mNewSeq:
    if n.len >= 3:
      # 2-arg form: newSeq(s, len)
      let lv = cg.emitLValue(n[1])
      let lenV = cg.toI64(cg.emitExpr(n[2]))
      let el = cg.tc.getLayout(lv.layout.elemType)
      cg.w.emitInst("call @__nim_seq_new(" & lv.addrReg & ", " & lenV & ", " & $max(1, el.size) & ")")
      return PirVal(reg: "0", typ: n.typ, layout: resL)
    else:
      # 1-arg form: newSeq[T](len)
      let lenV = cg.toI64(cg.emitExpr(n[1]))
      let sl = cg.w.allocaBytes(16, 8)
      let el = cg.tc.getLayout(resL.elemType)
      cg.w.emitInst("call @__nim_seq_new(" & sl & ", " & lenV & ", " & $max(1, el.size) & ")")
      return PirVal(reg: sl, typ: n.typ, layout: resL)

  of mNewSeqOfCap:
    let capV = cg.toI64(cg.emitExpr(n[1]))
    let sl = cg.w.allocaBytes(16, 8)
    let el = cg.tc.getLayout(resL.elemType)
    cg.w.emitInst("call @__nim_seq_new_cap(" & sl & ", " & capV & ", " & $max(1, el.size) & ")")
    return PirVal(reg: sl, typ: n.typ, layout: resL)

  of mSetLengthStr:
    let lv = cg.emitLValue(n[1])
    let nlen = cg.toI64(cg.emitExpr(n[2]))
    cg.w.emitInst("call @__nim_str_set_len(" & lv.addrReg & ", " & nlen & ")")
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mSetLengthSeq, mSetLengthSeqUninit:
    let lv = cg.emitLValue(n[1])
    let nlen = cg.toI64(cg.emitExpr(n[2]))
    let el = cg.tc.getLayout(lv.layout.elemType)
    cg.w.emitInst("call @__nim_seq_set_len(" & lv.addrReg & ", " & nlen & ", " & $max(1, el.size) & ")")
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mAppendStrCh:
    let lv = cg.emitLValue(n[1])
    let chV = cg.emitExpr(n[2])
    let ch8 = cg.coerceScalar(chV.reg, chV.layout, PirTypeLayout(kind: ptkChar, pirTy: "i8", size: 1, align: 1))
    cg.w.emitInst("call @__nim_str_append_char(" & lv.addrReg & ", " & ch8 & ")")
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mAppendStrStr:
    let lv = cg.emitLValue(n[1])
    let sv = cg.emitToStr(cg.emitExpr(n[2]))
    cg.w.emitInst("call @__nim_str_append_str(" & lv.addrReg & ", " & sv.reg & ")")
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mConStrStr:
    let sl = cg.w.allocaBytes(16, 8)
    cg.emitZeroSlot(sl, strL)
    for i in 1..<n.len:
      let sv = cg.emitToStr(cg.emitExpr(n[i]))
      cg.w.emitInst("call @__nim_str_append_str(" & sl & ", " & sv.reg & ")")
    return PirVal(reg: sl, typ: n.typ, layout: strL)

  of mAppendSeqElem:
    let lv = cg.emitLValue(n[1])
    let el = cg.tc.getLayout(lv.layout.elemType)
    let ev = cg.emitExpr(n[2])
    let tmp = cg.w.allocaBytes(max(1, el.size), max(1, el.align))
    cg.emitCopyVal(tmp, ev, el)
    cg.w.emitInst("call @__nim_seq_add(" & lv.addrReg & ", " & tmp & ", " & $max(1, el.size) & ")")
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mArrToSeq, mOpenArrayToSeq:
    let sl = cg.w.allocaBytes(16, 8)
    let el = cg.tc.getLayout(resL.elemType)
    let arg = n[1]
    if arg.kind == nkBracket:
      let cnt = arg.len
      cg.w.emitInst("call @__nim_seq_new(" & sl & ", " & $cnt & ", " & $max(1, el.size) & ")")
      if cnt > 0:
        let dp = cg.w.fresh("%asd")
        cg.w.emitInst(dp & " = call @__nim_seq_data(" & sl & ")")
        for i in 0..<cnt:
          let ev = cg.emitExpr(arg[i])
          let ep = cg.emitPtrOffset(dp, i * max(1, el.size), "%ase")
          cg.emitCopyVal(ep, ev, el)
      return PirVal(reg: sl, typ: n.typ, layout: resL)
    let av = cg.emitExpr(arg)
    if av.layout.kind == ptkArray:
      cg.w.emitInst("call @__nim_seq_new(" & sl & ", " & $av.layout.arrayLen & ", " & $max(1, el.size) & ")")
      if av.layout.arrayLen > 0:
        let dp = cg.w.fresh("%asd")
        cg.w.emitInst(dp & " = call @__nim_seq_data(" & sl & ")")
        cg.emitElemLoopCopy(dp, av.reg, $av.layout.arrayLen, resL.elemType, el)
      return PirVal(reg: sl, typ: n.typ, layout: resL)
    if av.layout.kind == ptkOpenArray:
      let sp = cg.w.fresh("%oap")
      let lp = cg.emitPtrOffset(av.reg, 8, "%oalp")
      let cnt = cg.w.fresh("%oal")
      cg.w.emitInst(sp & " = load.ptr " & av.reg & ", align 8")
      cg.w.emitInst(cnt & " = load.i64 " & lp & ", align 8")
      cg.w.emitInst("call @__nim_seq_new(" & sl & ", " & cnt & ", " & $max(1, el.size) & ")")
      let dp = cg.w.fresh("%asd")
      cg.w.emitInst(dp & " = call @__nim_seq_data(" & sl & ")")
      cg.emitElemLoopCopy(dp, sp, cnt, resL.elemType, el)
      return PirVal(reg: sl, typ: n.typ, layout: resL)
    cg.emitCopyVal(sl, av, resL)
    return PirVal(reg: sl, typ: n.typ, layout: resL)

  of mBoolToStr, mCharToStr, mEnumToStr, mCStrToStr, mStrToStr:
    let v = cg.emitExpr(n[1])
    return cg.emitToStr(v)

  of mInSet:
    let setV = cg.emitExpr(n[1])
    let elemV = cg.emitExpr(n[2])
    var idx = cg.toI64(elemV)
    if setV.layout.kind == ptkSmallSet:
      let pty = setV.layout.pirTy
      let sm = cg.emitSmallSetMask(idx, setV.layout)
      let m = cg.w.fresh("%sm")
      let c = cg.w.fresh("%sc")
      cg.w.emitInst(m & " = and." & pty & " " & setV.reg & ", " & sm.mask)
      cg.w.emitInst(c & " = cmp_ne." & pty & " " & m & ", 0")
      return PirVal(reg: c, typ: n.typ, layout: boolL)
    else:
      if setV.layout.firstOrd != 0:
        let adj = cg.w.fresh("%si")
        cg.w.emitInst(adj & " = sub.i64 " & idx & ", " & $setV.layout.firstOrd)
        idx = adj
      let r = cg.w.fresh("%lsin")
      cg.w.emitInst(r & " = call @__nim_set_in(" & setV.reg & ", " & idx & ", " & $setV.layout.size & ")")
      return PirVal(reg: r, typ: n.typ, layout: boolL)

  of mIncl, mExcl:
    let lv = cg.emitLValue(n[1])
    let elemV = cg.emitExpr(n[2])
    var idx = cg.toI64(elemV)
    if lv.layout.kind == ptkSmallSet:
      let cur = cg.emitLoadVal(lv.addrReg, lv.typ, lv.layout, lv.align)
      let pty = lv.layout.pirTy
      let sm = cg.emitSmallSetMask(idx, lv.layout)
      let res = cg.w.fresh("%sr")
      if mg == mIncl:
        cg.w.emitInst(res & " = or." & pty & " " & cur.reg & ", " & sm.mask)
      else:
        let nb = cg.w.fresh("%snb")
        cg.w.emitInst(nb & " = not." & pty & " " & sm.mask)
        cg.w.emitInst(res & " = and." & pty & " " & cur.reg & ", " & nb)
      cg.w.emitInst("store." & pty & " " & res & ", " & lv.addrReg & ", align " & $lv.align)
    else:
      if lv.layout.firstOrd != 0:
        let adj = cg.w.fresh("%si")
        cg.w.emitInst(adj & " = sub.i64 " & idx & ", " & $lv.layout.firstOrd)
        idx = adj
      let fn = if mg == mIncl: "@__nim_set_incl" else: "@__nim_set_excl"
      cg.w.emitInst("call " & fn & "(" & lv.addrReg & ", " & idx & ", " & $lv.layout.size & ")")
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mCard:
    let setV = cg.emitExpr(n[1])
    if setV.layout.kind == ptkSmallSet:
      let r = cg.w.fresh("%crd")
      cg.w.emitInst(r & " = popcnt." & setV.layout.pirTy & " " & setV.reg)
      let rL = PirTypeLayout(kind: ptkUInt, pirTy: setV.layout.pirTy, size: setV.layout.size, align: setV.layout.align)
      return PirVal(reg: cg.coerceScalar(r, rL, resL), typ: n.typ, layout: resL)
    else:
      let r = cg.w.fresh("%crd")
      cg.w.emitInst(r & " = call @__nim_set_card(" & setV.reg & ", " & $setV.layout.size & ")")
      return PirVal(reg: cg.coerceScalar(r, i64L, resL), typ: n.typ, layout: resL)

  of mPlusSet, mMinusSet, mMulSet, mXorSet, mEqSet, mLeSet, mLtSet:
    return cg.emitSetOp(mg, n[1], n[2], n.typ)

  of mOf:
    let va = cg.emitExpr(n[1])
    var targetT = n[2].typ
    if targetT != nil and targetT.kind == tyTypeDesc and targetT.len > 0:
      targetT = targetT[0]
    let tiSym = cg.tc.getOrEmitTypeInfo(targetT)
    let tgtReg = cg.w.fresh("%oti")
    cg.w.emitInst(tgtReg & " = addr " & tiSym)
    # Handle nil ref safely
    var objPtr = va.reg
    if va.layout.kind == ptkPtr:
      let sl = cg.w.allocaBytes(1, 1)
      let lNn = cg.w.fresh("of_nn")
      let lNl = cg.w.fresh("of_nl")
      let lDn = cg.w.fresh("of_dn")
      let isN = cg.w.fresh("%ofn")
      cg.w.emitInst(isN & " = cmp_eq.ptr " & objPtr & ", null")
      cg.w.emitTerm("br " & isN & ", " & lNl & ", " & lNn)
      cg.w.emitLabel(lNl)
      cg.w.emitInst("store.i8 0, " & sl & ", align 1")
      cg.w.emitTerm("jmp " & lDn)
      cg.w.emitLabel(lNn)
      let subTi = cg.w.fresh("%sti")
      let ok = cg.w.fresh("%ofok")
      cg.w.emitInst(subTi & " = load.ptr " & objPtr & ", align 8")
      cg.w.emitInst(ok & " = call @__nim_is_subtype(" & subTi & ", " & tgtReg & ")")
      cg.w.emitInst("store.i8 " & ok & ", " & sl & ", align 1")
      cg.w.emitFallthrough(lDn)
      cg.w.emitLabel(lDn)
      let r = cg.w.fresh("%ofr")
      cg.w.emitInst(r & " = load.i8 " & sl & ", align 1")
      return PirVal(reg: r, typ: n.typ, layout: boolL)
    else:
      let subTi = cg.w.fresh("%sti")
      let r = cg.w.fresh("%ofr")
      cg.w.emitInst(subTi & " = load.ptr " & objPtr & ", align 8")
      cg.w.emitInst(r & " = call @__nim_is_subtype(" & subTi & ", " & tgtReg & ")")
      return PirVal(reg: r, typ: n.typ, layout: boolL)

  of mIsNil:
    let va = cg.emitExpr(n[1])
    let c = cg.w.fresh("%isc")
    if va.layout.kind == ptkClosure:
      let fp = cg.w.fresh("%cfp")
      cg.w.emitInst(fp & " = load.ptr " & va.reg & ", align 8")
      cg.w.emitInst(c & " = cmp_eq.ptr " & fp & ", null")
    else:
      cg.w.emitInst(c & " = cmp_eq.ptr " & va.reg & ", null")
    return PirVal(reg: c, typ: n.typ, layout: boolL)

  of mSwap:
    let la = cg.emitLValue(n[1])
    let lb = cg.emitLValue(n[2])
    let swAl = min(la.align, lb.align)
    let tmp = cg.w.allocaBytes(max(1, la.layout.size), max(1, la.layout.align))
    cg.w.emitInst("memmove " & tmp & ", " & la.addrReg & ", " & $max(1, la.layout.size) & ", align " & $la.align)
    cg.w.emitInst("memmove " & la.addrReg & ", " & lb.addrReg & ", " & $max(1, la.layout.size) & ", align " & $swAl)
    cg.w.emitInst("memmove " & lb.addrReg & ", " & tmp & ", " & $max(1, la.layout.size) & ", align " & $lb.align)
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mMinI, mMaxI:
    let va = cg.emitExpr(n[1])
    let vb = cg.emitExpr(n[2])
    let a = cg.coerceScalar(va.reg, va.layout, resL)
    let b = cg.coerceScalar(vb.reg, vb.layout, resL)
    let r = cg.w.fresh("%mm")
    if resL.kind != ptkFloat:
      let op = if resL.isSigned:
                 (if mg == mMinI: "min_s." else: "max_s.")
               else:
                 (if mg == mMinI: "min_u." else: "max_u.")
      cg.w.emitInst(r & " = " & op & resL.pirTy & " " & a & ", " & b)
      return PirVal(reg: r, typ: n.typ, layout: resL)
    let c = cg.w.fresh("%mc")
    let op = if mg == mMinI: "fcmp_olt." else: "fcmp_ogt."
    cg.w.emitInst(c & " = " & op & resL.pirTy & " " & a & ", " & b)
    cg.w.emitInst(r & " = select." & resL.pirTy & " " & c & ", " & a & ", " & b)
    return PirVal(reg: r, typ: n.typ, layout: resL)

  of mDefault, mZeroDefault:
    if resL.isAgg:
      let sl = cg.w.allocaBytes(max(1, resL.size), max(1, resL.align))
      cg.emitZeroSlot(sl, resL)
      return PirVal(reg: sl, typ: n.typ, layout: resL)
    if resL.kind == ptkPtr: return PirVal(reg: "null", typ: n.typ, layout: resL)
    if resL.kind == ptkFloat:
      let z = if resL.pirTy == "f32": fmtF32Hex(0.0) else: fmtF64Hex(0.0)
      return PirVal(reg: z, typ: n.typ, layout: resL)
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mWasMoved:
    let lv = cg.emitLValue(n[1])
    cg.emitZeroSlot(lv.addrReg, lv.layout, lv.align)
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mMove:
    let lv = cg.emitLValue(n[1])
    if lv.layout.isAgg:
      let sl = cg.w.allocaBytes(max(1, lv.layout.size), max(1, lv.layout.align))
      cg.w.emitInst("memmove " & sl & ", " & lv.addrReg & ", " & $max(1, lv.layout.size) & ", align " & $lv.align)
      cg.emitZeroSlot(lv.addrReg, lv.layout, lv.align)
      return PirVal(reg: sl, typ: n.typ, layout: lv.layout)
    let v = cg.emitLoadVal(lv.addrReg, lv.typ, lv.layout, lv.align)
    cg.emitZeroSlot(lv.addrReg, lv.layout, lv.align)
    return v

  of mAddr:
    let lv = cg.emitLValue(n[1])
    return PirVal(reg: lv.addrReg, typ: n.typ, layout: resL)

  of mDotDot:
    # Construct HSlice[T, U] aggregate { a: n[1], b: n[2] }
    let sl = cg.w.allocaBytes(max(1, resL.size), max(1, resL.align))
    cg.emitZeroSlot(sl, resL)
    if resL.fields.len >= 2 and n.len >= 3:
      for idx in 0..1:
        let f = resL.fields[idx]
        let fv = cg.emitExpr(n[idx + 1])
        let fp = cg.emitPtrOffset(sl, f.offset, "%slf")
        cg.emitCopyVal(fp, fv, cg.tc.getLayout(f.typ))
    return PirVal(reg: sl, typ: n.typ, layout: resL)

  of mSlice:
    # Slice on string/seq/array -> check openArray BEFORE string!
    let baseV = cg.emitExpr(n[1])
    let lo = cg.toI64(cg.emitExpr(n[2]))
    let hi = cg.toI64(cg.emitExpr(n[3]))
    if resL.kind == ptkOpenArray:
      return cg.emitSliceOpenArray(baseV, lo, hi, n.typ, resL)
    if resL.kind == ptkSeq:
      let el = cg.tc.getLayout(resL.elemType)
      let esz = max(1, el.size)
      let sl = cg.w.allocaBytes(16, 8)
      let diff = cg.w.fresh("%sd")
      let cnt  = cg.w.fresh("%sc")
      let zero = cg.w.fresh("%sz")
      let pos  = cg.w.fresh("%sp")
      cg.w.emitInst(diff & " = sub.i64 " & hi & ", " & lo)
      cg.w.emitInst(cnt & " = add.i64 " & diff & ", 1")
      cg.w.emitInst(pos & " = cmp_gt_s.i64 " & cnt & ", 0")
      cg.w.emitInst(zero & " = select.i64 " & pos & ", " & cnt & ", 0")
      cg.w.emitInst("call @__nim_seq_new(" & sl & ", " & zero & ", " & $esz & ")")
      let dstP = cg.w.fresh("%sdp")
      cg.w.emitInst(dstP & " = call @__nim_seq_data(" & sl & ")")
      var srcBase = ""
      if baseV.layout.kind == ptkSeq:
        srcBase = cg.w.fresh("%ssp")
        cg.w.emitInst(srcBase & " = call @__nim_seq_data(" & baseV.reg & ")")
      elif baseV.layout.kind == ptkOpenArray:
        srcBase = cg.w.fresh("%ssp")
        cg.w.emitInst(srcBase & " = load.ptr " & baseV.reg & ", align 8")
      else:
        srcBase = baseV.reg
      var adjLo = lo
      if baseV.layout.kind == ptkArray and baseV.layout.firstOrd != 0:
        adjLo = cg.w.fresh("%salo")
        cg.w.emitInst(adjLo & " = sub.i64 " & lo & ", " & $baseV.layout.firstOrd)
      let bOff = cg.w.fresh("%sbo")
      let srcP = cg.w.fresh("%ssp2")
      cg.w.emitInst(bOff & " = mul.i64 " & adjLo & ", " & $esz)
      cg.w.emitInst(srcP & " = ptr_add.i64 " & srcBase & ", " & bOff)
      cg.emitElemLoopCopy(dstP, srcP, zero, resL.elemType, el)
      return PirVal(reg: sl, typ: n.typ, layout: resL)
    if resL.kind == ptkStr or baseV.layout.kind == ptkStr:
      let outSl = cg.w.allocaBytes(16, 8)
      cg.w.emitInst("call @__nim_str_substr(" & outSl & ", " & baseV.reg & ", " & lo & ", " & hi & ")")
      return PirVal(reg: outSl, typ: n.typ, layout: strL)
    return baseV

  of mFinished:
    var envPtr = "null"
    if n.len >= 2:
      if n[1].kind == nkClosure and n[1].len >= 2:
        envPtr = cg.emitExpr(n[1][1]).reg
      else:
        let cv = cg.emitExpr(n[1])
        if cv.layout.kind == ptkClosure:
          let ep = cg.emitPtrOffset(cv.reg, 8, "%fep")
          envPtr = cg.w.fresh("%fenv")
          cg.w.emitInst(envPtr & " = load.ptr " & ep & ", align 8")
        else:
          envPtr = cv.reg
    let sl = cg.w.allocaBytes(1, 1)
    cg.w.emitInst("store.i8 1, " & sl & ", align 1")
    let isN = cg.w.fresh("%fn")
    let lChk = cg.w.fresh("fchk")
    let lDn = cg.w.fresh("fdn")
    cg.w.emitInst(isN & " = cmp_eq.ptr " & envPtr & ", null")
    cg.w.emitTerm("br " & isN & ", " & lDn & ", " & lChk)
    cg.w.emitLabel(lChk)
    let stPtr = cg.emitPtrOffset(envPtr, cg.w.ptrBytes, "%fstp")
    let stVal = cg.w.fresh("%fst")
    let done = cg.w.fresh("%fok")
    let pInt = cg.w.ptrIntTy()
    cg.w.emitInst(stVal & " = load." & pInt & " " & stPtr & ", align " & $cg.w.ptrBytes)
    cg.w.emitInst(done & " = cmp_lt_s." & pInt & " " & stVal & ", 0")
    cg.w.emitInst("store.i8 " & done & ", " & sl & ", align 1")
    cg.w.emitFallthrough(lDn)
    cg.w.emitLabel(lDn)
    let r = cg.w.fresh("%fin")
    cg.w.emitInst(r & " = load.i8 " & sl & ", align 1")
    return PirVal(reg: r, typ: n.typ, layout: boolL)

  of mExit:
    let code = if n.len >= 2: cg.toI64(cg.emitExpr(n[1])) else: "0"
    cg.w.emitInst("call @__nim_quit(" & code & ")")
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mDestroy, mGCref, mGCunref, mTrace:
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mEnsureMove:
    if n.len >= 2:
      return cg.emitExpr(n[1])
    return PirVal(reg: "0", typ: n.typ, layout: resL)

  of mDup:
    let va = cg.emitExpr(n[1])
    if resL.isAgg:
      let sl = cg.w.allocaBytes(max(1, resL.size), max(1, resL.align))
      cg.emitCopyVal(sl, va, resL)
      return PirVal(reg: sl, typ: n.typ, layout: resL)
    if resL.kind != ptkVoid:
      let sv = cg.coerceScalar(va.reg, va.layout, resL)
      let r = cg.w.fresh("%dup")
      cg.w.emitInst(r & " = copy." & resL.pirTy & " " & sv)
      return PirVal(reg: r, typ: n.typ, layout: resL)
    return va

  else:
    # Fallback for unhandled magics (e.g., mStaticExec / mArrGet)
    if n.len >= 2:
      return cg.emitExpr(n[1])
    return PirVal(reg: "0", typ: n.typ, layout: resL)

proc emitWriteFileVal(cg: PirCodegen; fileReg: string; v: PirVal) =
  case v.layout.kind
  of ptkOpenArray:
    let elemT = v.layout.elemType
    let el = cg.tc.getLayout(elemT)
    let esz = max(1, el.size)
    let dp = cg.w.fresh("%wdp")
    let lp = cg.emitPtrOffset(v.reg, 8, "%wlp")
    let cnt = cg.w.fresh("%wcn")
    cg.w.emitInst(dp & " = load.ptr " & v.reg & ", align 8")
    cg.w.emitInst(cnt & " = load.i64 " & lp & ", align 8")
    let idxSl = cg.w.allocaBytes(8, 8)
    cg.w.emitInst("store.i64 0, " & idxSl & ", align 8")
    let lH = cg.w.fresh("woah")
    let lB = cg.w.fresh("woab")
    let lE = cg.w.fresh("woae")
    cg.w.emitTerm("jmp " & lH)
    cg.w.emitLabel(lH)
    let idx = cg.w.fresh("%wi")
    let ok = cg.w.fresh("%wok")
    cg.w.emitInst(idx & " = load.i64 " & idxSl & ", align 8")
    cg.w.emitInst(ok & " = cmp_lt_s.i64 " & idx & ", " & cnt)
    cg.w.emitTerm("br " & ok & ", " & lB & ", " & lE)
    cg.w.emitLabel(lB)
    var bOff = idx
    if esz != 1:
      bOff = cg.w.fresh("%wbo")
      cg.w.emitInst(bOff & " = mul.i64 " & idx & ", " & $esz)
    let ep = cg.w.fresh("%wep")
    cg.w.emitInst(ep & " = ptr_add.i64 " & dp & ", " & bOff)
    let ev = cg.emitLoadVal(ep, elemT, el)
    let sv = cg.emitToStr(ev)
    cg.w.emitInst("call @__nim_file_write_str(" & fileReg & ", " & sv.reg & ")")
    let ni = cg.w.fresh("%wni")
    cg.w.emitInst(ni & " = add.i64 " & idx & ", 1")
    cg.w.emitInst("store.i64 " & ni & ", " & idxSl & ", align 8")
    cg.w.emitTerm("jmp " & lH)
    cg.w.emitLabel(lE)
  of ptkArray:
    let elemT = v.layout.elemType
    let el = cg.tc.getLayout(elemT)
    let esz = max(1, el.size)
    if v.layout.arrayLen > 0:
      let idxSl = cg.w.allocaBytes(8, 8)
      cg.w.emitInst("store.i64 0, " & idxSl & ", align 8")
      let lH = cg.w.fresh("wah")
      let lB = cg.w.fresh("wab")
      let lE = cg.w.fresh("wae")
      cg.w.emitTerm("jmp " & lH)
      cg.w.emitLabel(lH)
      let idx = cg.w.fresh("%wai")
      let ok = cg.w.fresh("%waok")
      cg.w.emitInst(idx & " = load.i64 " & idxSl & ", align 8")
      cg.w.emitInst(ok & " = cmp_lt_s.i64 " & idx & ", " & $v.layout.arrayLen)
      cg.w.emitTerm("br " & ok & ", " & lB & ", " & lE)
      cg.w.emitLabel(lB)
      var bOff = idx
      if esz != 1:
        bOff = cg.w.fresh("%wabo")
        cg.w.emitInst(bOff & " = mul.i64 " & idx & ", " & $esz)
      let ep = cg.w.fresh("%waep")
      cg.w.emitInst(ep & " = ptr_add.i64 " & v.reg & ", " & bOff)
      let ev = cg.emitLoadVal(ep, elemT, el)
      let sv = cg.emitToStr(ev)
      cg.w.emitInst("call @__nim_file_write_str(" & fileReg & ", " & sv.reg & ")")
      let ni = cg.w.fresh("%wani")
      cg.w.emitInst(ni & " = add.i64 " & idx & ", 1")
      cg.w.emitInst("store.i64 " & ni & ", " & idxSl & ", align 8")
      cg.w.emitTerm("jmp " & lH)
      cg.w.emitLabel(lE)
  else:
    let sv = cg.emitToStr(v)
    cg.w.emitInst("call @__nim_file_write_str(" & fileReg & ", " & sv.reg & ")")

proc emitWriteFileArg(cg: PirCodegen; fileReg: string; argNode: PNode) =
  var arg = argNode
  while arg != nil and arg.kind in {nkHiddenStdConv, nkHiddenSubConv} and arg.len >= 2 and arg[1].kind == nkBracket:
    arg = arg[1]
  if arg != nil and arg.kind == nkBracket:
    for item in arg:
      cg.emitWriteFileArg(fileReg, item)
  else:
    cg.emitWriteFileVal(fileReg, cg.emitExpr(arg))

proc emitRuntimeHookCall(cg: PirCodegen; sym: PSym; n: PNode): tuple[handled: bool, val: PirVal] =
  let nm = sym.name.s
  let resL = cg.tc.getLayout(n.typ)
  let strL = PirTypeLayout(kind: ptkStr, pirTy: "ptr", size: 16, align: 8, isAgg: true)
  let i64L = PirTypeLayout(kind: ptkSInt, pirTy: "i64", size: 8, align: 8, isSigned: true)

  let isSys = cg.isSystemLikeModule(sym.owner)
  let ownerMod = getEnclosingModule(sym.owner)
  let isCmdMod = isSys or (isInNimLib(cg.graph.config, sym.owner) and ownerMod != nil and
                           ownerMod.name.s in ["cmdline", "os"])

  if isSys and (nm == "getCurrentException" or nm == "nimBorrowCurrentException"):
    let r = cg.w.fresh("%ce")
    cg.w.emitInst(r & " = call @__nim_exc_current()")
    return (true, PirVal(reg: r, typ: n.typ, layout: resL))
  if nm == "abs" and n.len == 2 and resL.kind == ptkFloat and
     (isSys or (isInNimLib(cg.graph.config, sym.owner) and toFilename(cg.graph.config, sym.info) == "system.nim")):
    let v = cg.emitExpr(n[1])
    let av = cg.coerceScalar(v.reg, v.layout, resL)
    let r = cg.w.fresh("%fabs")
    cg.w.emitInst(r & " = fabs." & resL.pirTy & " " & av)
    return (true, PirVal(reg: r, typ: n.typ, layout: resL))
  if isSys:
    if nm in ["alloc", "allocImpl", "allocShared", "allocSharedImpl"]:
      let sz = cg.toI64(cg.emitExpr(n[1]))
      let r = cg.w.fresh("%al")
      cg.w.emitInst(r & " = call @__nim_alloc(" & sz & ")")
      return (true, PirVal(reg: r, typ: n.typ, layout: resL))
    if nm in ["alloc0", "alloc0Impl", "allocShared0", "allocShared0Impl"]:
      let sz = cg.toI64(cg.emitExpr(n[1]))
      let r = cg.w.fresh("%al")
      cg.w.emitInst(r & " = call @__nim_alloc0(" & sz & ")")
      return (true, PirVal(reg: r, typ: n.typ, layout: resL))
    if nm in ["dealloc", "deallocImpl", "deallocShared", "deallocSharedImpl"]:
      let p = cg.emitExpr(n[1]).reg
      cg.w.emitInst("call @__nim_dealloc(" & p & ")")
      return (true, PirVal(reg: "0", typ: n.typ, layout: resL))
    if nm in ["realloc", "reallocImpl", "reallocShared", "reallocSharedImpl"]:
      let p = cg.emitExpr(n[1]).reg
      let nsz = cg.toI64(cg.emitExpr(n[2]))
      let r = cg.w.fresh("%ral")
      cg.w.emitInst(r & " = call @__nim_realloc(" & p & ", 0, " & nsz & ")")
      return (true, PirVal(reg: r, typ: n.typ, layout: resL))
    if nm in ["copyMem", "moveMem"]:
      let dst = cg.emitExpr(n[1]).reg
      let src = cg.emitExpr(n[2]).reg
      let sz  = cg.toI64(cg.emitExpr(n[3]))
      let op  = if nm == "copyMem": "memcpy" else: "memmove"
      cg.emitCheckedMemOp(op, dst, src, sz, 1)
      return (true, PirVal(reg: "0", typ: n.typ, layout: resL))
    if nm == "zeroMem":
      let dst = cg.emitExpr(n[1]).reg
      let sz  = cg.toI64(cg.emitExpr(n[2]))
      cg.emitCheckedMemset(dst, "0", sz, 1)
      return (true, PirVal(reg: "0", typ: n.typ, layout: resL))
    if nm == "equalMem":
      let a  = cg.emitExpr(n[1]).reg
      let b  = cg.emitExpr(n[2]).reg
      let sz = cg.toI64(cg.emitExpr(n[3]))
      let resSl = cg.w.allocaBytes(1, 1)
      cg.w.emitInst("store.i8 1, " & resSl & ", align 1")
      let pos = cg.w.fresh("%emp")
      let lDo = cg.w.fresh("em_do")
      let lDn = cg.w.fresh("em_dn")
      cg.w.emitInst(pos & " = cmp_gt_s.i64 " & sz & ", 0")
      cg.w.emitTerm("br " & pos & ", " & lDo & ", " & lDn)
      cg.w.emitLabel(lDo)
      let mc = cg.w.fresh("%mc")
      let c0 = cg.w.fresh("%c0")
      cg.w.emitInst(mc & " = call @memcmp(" & a & ", " & b & ", " & sz & ")")
      cg.w.emitInst(c0 & " = cmp_eq.i32 " & mc & ", 0")
      cg.w.emitInst("store.i8 " & c0 & ", " & resSl & ", align 1")
      cg.w.emitFallthrough(lDn)
      cg.w.emitLabel(lDn)
      let c = cg.w.fresh("%c")
      cg.w.emitInst(c & " = load.i8 " & resSl & ", align 1")
      return (true, PirVal(reg: c, typ: n.typ, layout: PirTypeLayout(kind: ptkBool, pirTy: "i8", size: 1, align: 1)))
    if nm == "reset":
      let lv = cg.emitLValue(n[1])
      cg.emitZeroSlot(lv.addrReg, lv.layout, lv.align)
      return (true, PirVal(reg: "0", typ: n.typ, layout: resL))
    if nm == "substr" and n.len >= 3:
      let sv = cg.emitExpr(n[1])
      let lo = cg.toI64(cg.emitExpr(n[2]))
      var hi = ""
      if n.len >= 4:
        hi = cg.toI64(cg.emitExpr(n[3]))
      else:
        let ln = cg.w.fresh("%sln")
        hi = cg.w.fresh("%shi")
        cg.w.emitInst(ln & " = load.i64 " & sv.reg & ", align 8")
        cg.w.emitInst(hi & " = sub.i64 " & ln & ", 1")
      let outSl = cg.w.allocaBytes(16, 8)
      cg.w.emitInst("call @__nim_str_substr(" & outSl & ", " & sv.reg & ", " & lo & ", " & hi & ")")
      return (true, PirVal(reg: outSl, typ: n.typ, layout: strL))
  if isSys and nm == "getCurrentExceptionMsg":
    let sl = cg.w.allocaBytes(16, 8)
    cg.w.emitInst("call @__nim_exc_msg(" & sl & ")")
    return (true, PirVal(reg: sl, typ: n.typ, layout: strL))
  if isSys and (nm == "failedAssertImpl" or nm == "raiseAssert"):
    let sv = if n.len >= 2: cg.emitToStr(cg.emitExpr(n[1])) else: cg.emitStrLitVal("assertion failed", nil)
    cg.w.emitInst("call @__nim_assert_fail(" & sv.reg & ")")
    return (true, PirVal(reg: "0", typ: n.typ, layout: resL))
  if isSys and nm == "quit":
    let code = if n.len >= 2: cg.toI64(cg.emitExpr(n[1])) else: "0"
    cg.w.emitInst("call @__nim_quit(" & code & ")")
    return (true, PirVal(reg: "0", typ: n.typ, layout: resL))
  if isCmdMod and nm == "paramCount":
    let r = cg.w.fresh("%pc")
    cg.w.emitInst(r & " = call @__nim_param_count()")
    return (true, PirVal(reg: cg.coerceScalar(r, i64L, resL), typ: n.typ, layout: resL))
  if isCmdMod and nm == "paramStr":
    let idx = cg.toI64(cg.emitExpr(n[1]))
    let sl = cg.w.allocaBytes(16, 8)
    cg.w.emitInst("call @__nim_param_str(" & sl & ", " & idx & ")")
    return (true, PirVal(reg: sl, typ: n.typ, layout: strL))
  if isSys and nm == "toOpenArray" and n.len >= 4:
    let mutHint = n[1].kind in {nkHiddenAddr, nkAddr} or
                  (n[1].typ != nil and n[1].typ.kind == tyVar)
    var bN = n[1]
    while bN != nil and bN.kind in {nkHiddenAddr, nkAddr} and bN.len > 0:
      bN = bN[0]
    let baseV = cg.emitExpr(bN)
    let lo = cg.toI64(cg.emitExpr(n[2]))
    let hi = cg.toI64(cg.emitExpr(n[3]))
    let oaL = cg.tc.getLayout(n.typ)
    return (true, cg.emitSliceOpenArray(baseV, lo, hi, n.typ, oaL, forMut = mutHint))
  if isSys and (nm == "write" or nm == "writeLine"):
    var fileReg = "null"
    var startIdx = 1
    if n.len >= 2 and cg.tc.getLayout(n[1].typ).kind == ptkPtr:
      fileReg = cg.emitExpr(n[1]).reg
      startIdx = 2
    for i in startIdx..<n.len:
      cg.emitWriteFileArg(fileReg, n[i])
    if nm == "writeLine":
      cg.w.emitInst("call @__nim_file_write_nl(" & fileReg & ")")
    return (true, PirVal(reg: "0", typ: n.typ, layout: resL))
  if isSys and nm == "flushFile" and n.len >= 2:
    let fileReg = cg.emitExpr(n[1]).reg
    cg.w.emitInst("call @__nim_file_flush(" & fileReg & ")")
    return (true, PirVal(reg: "0", typ: n.typ, layout: resL))
  if nm == "$" and isSys and n.len == 2:
    let argT = skipNimType(n[1].typ)
    let argL = cg.tc.getLayout(n[1].typ)
    if argL.kind in {ptkBool, ptkChar, ptkSInt, ptkUInt, ptkFloat, ptkStr} or
       (argL.kind == ptkPtr and argT != nil and argT.kind == tyCstring):
      let v = cg.emitExpr(n[1])
      return (true, cg.emitToStr(v))
  if nm == "&" and isSys and n.len == 3:
    if resL.kind == ptkStr:
      let sa = cg.emitToStr(cg.emitExpr(n[1]))
      let sb = cg.emitToStr(cg.emitExpr(n[2]))
      let sl = cg.w.allocaBytes(16, 8)
      cg.w.emitInst("call @__nim_str_concat(" & sl & ", " & sa.reg & ", " & sb.reg & ")")
      return (true, PirVal(reg: sl, typ: n.typ, layout: strL))
    if resL.kind == ptkSeq:
      let el = cg.tc.getLayout(resL.elemType)
      let esz = max(1, el.size)
      let needDC = resL.elemType != nil and cg.tc.needsDeepCopy(resL.elemType)
      let va = cg.emitExpr(n[1])
      let vb = cg.emitExpr(n[2])
      let sl = cg.w.allocaBytes(16, 8)
      if va.layout.kind == ptkSeq and vb.layout.kind == ptkSeq:
        if needDC:
          let la = cg.w.fresh("%scla")
          let lb = cg.w.fresh("%sclb")
          let tot = cg.w.fresh("%sctot")
          cg.w.emitInst(la & " = load.i64 " & va.reg & ", align 8")
          cg.w.emitInst(lb & " = load.i64 " & vb.reg & ", align 8")
          cg.w.emitInst(tot & " = add.i64 " & la & ", " & lb)
          cg.w.emitInst("call @__nim_seq_new(" & sl & ", " & tot & ", " & $esz & ")")
          let dp = cg.w.fresh("%scdp")
          let pa = cg.w.fresh("%scpa")
          let pb = cg.w.fresh("%scpb")
          cg.w.emitInst(dp & " = call @__nim_seq_data(" & sl & ")")
          cg.w.emitInst(pa & " = call @__nim_seq_data(" & va.reg & ")")
          cg.w.emitInst(pb & " = call @__nim_seq_data(" & vb.reg & ")")
          cg.emitElemLoopCopy(dp, pa, la, resL.elemType, el)
          let offA = cg.w.fresh("%scoa")
          let dpB = cg.w.fresh("%scdpb")
          cg.w.emitInst(offA & " = mul.i64 " & la & ", " & $esz)
          cg.w.emitInst(dpB & " = ptr_add.i64 " & dp & ", " & offA)
          cg.emitElemLoopCopy(dpB, pb, lb, resL.elemType, el)
        else:
          cg.w.emitInst("call @__nim_seq_concat(" & sl & ", " & va.reg & ", " & vb.reg & ", " & $esz & ")")
      elif va.layout.kind == ptkSeq:
        cg.emitCopyVal(sl, va, resL)
        let tmp = cg.w.allocaBytes(esz, max(1, el.align))
        cg.emitCopyVal(tmp, vb, el)
        cg.w.emitInst("call @__nim_seq_add(" & sl & ", " & tmp & ", " & $esz & ")")
      else:
        cg.w.emitInst("call @__nim_seq_new(" & sl & ", 0, " & $esz & ")")
        let tmp = cg.w.allocaBytes(esz, max(1, el.align))
        cg.emitCopyVal(tmp, va, el)
        cg.w.emitInst("call @__nim_seq_add(" & sl & ", " & tmp & ", " & $esz & ")")
        if vb.layout.kind == ptkSeq:
          if needDC:
            let lb = cg.w.fresh("%sclb")
            let tot = cg.w.fresh("%sctot")
            let sl2 = cg.w.allocaBytes(16, 8)
            cg.w.emitInst(lb & " = load.i64 " & vb.reg & ", align 8")
            cg.w.emitInst(tot & " = add.i64 1, " & lb)
            cg.w.emitInst("call @__nim_seq_new(" & sl2 & ", " & tot & ", " & $esz & ")")
            let dp = cg.w.fresh("%scdp")
            let pa = cg.w.fresh("%scpa")
            let pb = cg.w.fresh("%scpb")
            cg.w.emitInst(dp & " = call @__nim_seq_data(" & sl2 & ")")
            cg.w.emitInst(pa & " = call @__nim_seq_data(" & sl & ")")
            cg.w.emitInst(pb & " = call @__nim_seq_data(" & vb.reg & ")")
            cg.emitElemLoopCopy(dp, pa, "1", resL.elemType, el)
            let dpB = cg.emitPtrOffset(dp, esz, "%scdpb")
            cg.emitElemLoopCopy(dpB, pb, lb, resL.elemType, el)
            return (true, PirVal(reg: sl2, typ: n.typ, layout: resL))
          else:
            let sl2 = cg.w.allocaBytes(16, 8)
            cg.w.emitInst("call @__nim_seq_concat(" & sl2 & ", " & sl & ", " & vb.reg & ", " & $esz & ")")
            return (true, PirVal(reg: sl2, typ: n.typ, layout: resL))
      return (true, PirVal(reg: sl, typ: n.typ, layout: resL))
  if nm == "==" and isSys and n.len == 3:
    let la = cg.tc.getLayout(n[1].typ)
    let lb = cg.tc.getLayout(n[2].typ)
    if la.kind == ptkStr and lb.kind == ptkStr:
      let va = cg.emitExpr(n[1])
      let vb = cg.emitExpr(n[2])
      let r = cg.w.fresh("%eq")
      cg.w.emitInst(r & " = call @__nim_str_eq(" & va.reg & ", " & vb.reg & ")")
      return (true, PirVal(reg: r, typ: n.typ, layout: resL))
  if nm in ["=destroy", "=copy", "=sink", "=dup", "=wasMoved"] and isSys:
    if nm == "=copy" and n.len >= 3:
      let lv = cg.emitLValue(n[1])
      let rv = cg.emitExpr(n[2])
      cg.emitCopyVal(lv.addrReg, rv, lv.layout, lv.align)
    elif nm == "=sink" and n.len >= 3:
      let lv = cg.emitLValue(n[1])
      let rv = cg.emitExpr(n[2])
      if lv.layout.isAgg:
        cg.w.emitInst("memmove " & lv.addrReg & ", " & rv.reg & ", " & $max(1, lv.layout.size) & ", align " & $min(lv.align, max(1, rv.layout.align)))
      else:
        cg.emitCopyVal(lv.addrReg, rv, lv.layout, lv.align)
    elif nm == "=dup" and n.len >= 2:
      let rv = cg.emitExpr(n[1])
      if resL.isAgg:
        let sl = cg.w.allocaBytes(max(1, resL.size), max(1, resL.align))
        cg.emitCopyVal(sl, rv, resL)
        return (true, PirVal(reg: sl, typ: n.typ, layout: resL))
      return (true, rv)
    elif nm == "=wasMoved" and n.len >= 2:
      let lv = cg.emitLValue(n[1])
      cg.emitZeroSlot(lv.addrReg, lv.layout, lv.align)
    return (true, PirVal(reg: "0", typ: n.typ, layout: resL))

  return (false, PirVal())

proc emitCall(cg: PirCodegen; n: PNode): PirVal =
  let callee = n[0]
  let resL = cg.tc.getLayout(n.typ)

  # Direct symbol call (only for proc/func/method/converter/iterator, NOT proc variables!)
  if callee.kind == nkSym and callee.sym.kind in {skProc, skFunc, skMethod, skConverter, skIterator}:
    var sym = callee.sym
    if sym.magic != mNone:
      return cg.emitMagicCall(sym, n)
    let hk = cg.emitRuntimeHookCall(sym, n)
    if hk.handled: return hk.val
    if sym.kind == skMethod and sfDispatcher notin sym.flags and
       (cg.curProc == nil or sfDispatcher notin cg.curProc.flags):
      let d = getDispatcher(sym)
      if d != nil: sym = d

    let fnTyp = skipNimType(sym.typ)
    let isImport = sfImportc in sym.flags
    if isImport:
      let cname = extCSymName(sym)
      if n.len == 2 and resL.kind == ptkFloat:
        let fpOpc = case cname
          of "sqrt", "sqrtf":   "fsqrt"
          of "fabs", "fabsf":   "fabs"
          of "floor", "floorf": "floor"
          of "ceil", "ceilf":   "ceil"
          of "round", "roundf": "round"
          of "trunc", "truncf": "ftrunc"
          else: ""
        if fpOpc.len > 0:
          let argV = cg.emitExpr(n[1])
          let av = cg.coerceScalar(argV.reg, argV.layout, resL)
          let r = cg.w.fresh("%fp")
          cg.w.emitInst(r & " = " & fpOpc & "." & resL.pirTy & " " & av)
          return PirVal(reg: r, typ: n.typ, layout: resL)

      # Lower Nim branch-hint macros & GCC/Clang bitops builtins directly to PIR HIR!
      if n.len == 2 and cname in ["NIM_LIKELY", "NIM_UNLIKELY"]:
        let argV = cg.emitExpr(n[1])
        return PirVal(reg: cg.coerceScalar(argV.reg, argV.layout, resL), typ: n.typ, layout: resL)
      if n.len == 3 and cname == "__builtin_expect":
        let argV = cg.emitExpr(n[1])
        return PirVal(reg: cg.coerceScalar(argV.reg, argV.layout, resL), typ: n.typ, layout: resL)

      if n.len == 2:
        var bitOpc = ""
        var bitTy = ""
        var isParity = false
        var isFfs = false
        case cname
        of "__builtin_popcount":   bitOpc = "popcnt"; bitTy = "i32"
        of "__builtin_popcountl":  bitOpc = "popcnt"; bitTy = cg.w.ptrIntTy()
        of "__builtin_popcountll": bitOpc = "popcnt"; bitTy = "i64"
        of "__builtin_clz":        bitOpc = "clz";    bitTy = "i32"
        of "__builtin_clzl":       bitOpc = "clz";    bitTy = cg.w.ptrIntTy()
        of "__builtin_clzll":      bitOpc = "clz";    bitTy = "i64"
        of "__builtin_ctz":        bitOpc = "ctz";    bitTy = "i32"
        of "__builtin_ctzl":       bitOpc = "ctz";    bitTy = cg.w.ptrIntTy()
        of "__builtin_ctzll":      bitOpc = "ctz";    bitTy = "i64"
        of "__builtin_bswap16":    bitOpc = "bswap";  bitTy = "i16"
        of "__builtin_bswap32":    bitOpc = "bswap";  bitTy = "i32"
        of "__builtin_bswap64":    bitOpc = "bswap";  bitTy = "i64"
        of "__builtin_parity":     bitOpc = "popcnt"; bitTy = "i32"; isParity = true
        of "__builtin_parityl":    bitOpc = "popcnt"; bitTy = cg.w.ptrIntTy(); isParity = true
        of "__builtin_parityll":   bitOpc = "popcnt"; bitTy = "i64"; isParity = true
        of "__builtin_ffs":        bitOpc = "ctz";    bitTy = "i32"; isFfs = true
        of "__builtin_ffsl":       bitOpc = "ctz";    bitTy = cg.w.ptrIntTy(); isFfs = true
        of "__builtin_ffsll":      bitOpc = "ctz";    bitTy = "i64"; isFfs = true
        else: discard
        if bitOpc.len > 0:
          let argV = cg.emitExpr(n[1])
          if cname.endsWith("l") and not cname.endsWith("ll") and argV.layout.pirTy in ["i32", "i64"]:
            bitTy = argV.layout.pirTy
          let bsz = intBits(bitTy) div 8
          let opL = PirTypeLayout(kind: ptkUInt, pirTy: bitTy, size: bsz, align: bsz)
          let av = cg.coerceScalar(argV.reg, argV.layout, opL)
          let r = cg.w.fresh("%bo")
          cg.w.emitInst(r & " = " & bitOpc & "." & bitTy & " " & av)
          var finR = r
          if isParity:
            finR = cg.w.fresh("%bop")
            cg.w.emitInst(finR & " = and." & bitTy & " " & r & ", 1")
          elif isFfs:
            let isZ = cg.w.fresh("%boz")
            let p1 = cg.w.fresh("%bop1")
            finR = cg.w.fresh("%bof")
            cg.w.emitInst(isZ & " = cmp_eq." & bitTy & " " & av & ", 0")
            cg.w.emitInst(p1 & " = add." & bitTy & " " & r & ", 1")
            cg.w.emitInst(finR & " = select." & bitTy & " " & isZ & ", 0, " & p1)
          return PirVal(reg: cg.coerceScalar(finR, opL, resL), typ: n.typ, layout: resL)

      if n.len == 3:
        var rotOpc = ""
        var rotTy = ""
        case cname
        of "__builtin_rotateleft8":   rotOpc = "rotl"; rotTy = "i8"
        of "__builtin_rotateleft16":  rotOpc = "rotl"; rotTy = "i16"
        of "__builtin_rotateleft32":  rotOpc = "rotl"; rotTy = "i32"
        of "__builtin_rotateleft64":  rotOpc = "rotl"; rotTy = "i64"
        of "__builtin_rotateright8":  rotOpc = "rotr"; rotTy = "i8"
        of "__builtin_rotateright16": rotOpc = "rotr"; rotTy = "i16"
        of "__builtin_rotateright32": rotOpc = "rotr"; rotTy = "i32"
        of "__builtin_rotateright64": rotOpc = "rotr"; rotTy = "i64"
        else: discard
        if rotOpc.len > 0:
          let rsz = intBits(rotTy) div 8
          let opL = PirTypeLayout(kind: ptkUInt, pirTy: rotTy, size: rsz, align: rsz)
          let av = cg.coerceScalar(cg.emitExpr(n[1]).reg, cg.tc.getLayout(n[1].typ), opL)
          let sv = cg.coerceScalar(cg.emitExpr(n[2]).reg, cg.tc.getLayout(n[2].typ), opL)
          let r = cg.w.fresh("%rot")
          cg.w.emitInst(r & " = " & rotOpc & "." & rotTy & " " & av & ", " & sv)
          return PirVal(reg: cg.coerceScalar(r, opL, resL), typ: n.typ, layout: resL)

    let fnSym = if isImport: cg.declareImportcExtern(sym) else: cg.symPirName(sym)
    if not isImport:
      cg.queueProc(sym)

    var argRegs: seq[string] = @[]
    var sretSlot = ""
    let useSret = resL.isAgg
    if useSret:
      sretSlot = cg.w.allocaBytes(max(1, resL.size), max(1, resL.align))
      cg.emitZeroSlot(sretSlot, resL)
      argRegs.add(sretSlot)

    let paramCount = if fnTyp != nil and fnTyp.kind == tyProc: fnTyp.len - 1 else: 0
    let isVarargs = isImport and fnTyp != nil and fnTyp.kind == tyProc and tfVarargs in fnTyp.flags
    for i in 1..<n.len:
      let argN = n[i]
      let pTyp = if i <= paramCount: fnTyp[i] else: argN.typ
      let pL = cg.tc.getLayout(pTyp)
      let isVaArg = isVarargs and i > paramCount
      if pTyp != nil and pTyp.kind == tyVar:
        let innerT = if pTyp.len > 0: skipNimType(pTyp.elementType) else: nil
        if innerT != nil and innerT.kind in {tyOpenArray, tyVarargs}:
          let oa = cg.makeOpenArray(argN, if innerT.len > 0: innerT.elementType else: nil, forMut = true)
          argRegs.add(oa.reg)
        else:
          let lv = cg.emitLValue(argN)
          argRegs.add(lv.addrReg)
      elif pL.kind == ptkOpenArray:
        let oa = cg.makeOpenArray(argN, pL.elemType)
        argRegs.add(oa.reg)
      elif pL.isAgg:
        let v = cg.emitExpr(argN)
        var argPtr = ""
        if pL.kind == ptkClosure and v.layout.kind == ptkPtr:
          argPtr = cg.emitNullEnvClosure(v.reg)
        elif v.layout.isAgg:
          let tmp = cg.w.allocaBytes(max(1, pL.size), max(1, pL.align))
          cg.emitCopyVal(tmp, v, pL)
          argPtr = tmp
        else:
          let tmp = cg.w.allocaBytes(max(1, pL.size), max(1, pL.align))
          cg.emitZeroSlot(tmp, pL)
          argPtr = tmp
        if isVaArg:
          argRegs.add(argPtr & ": byval(" & cg.tc.getOrEmitPirType(pTyp) & ")")
        else:
          argRegs.add(argPtr)
      else:
        let v = cg.emitExpr(argN)
        var argVal = ""
        if pTyp != nil and skipNimType(pTyp).kind == tyCstring and v.layout.kind == ptkStr:
          let cs = cg.w.fresh("%cs")
          cg.w.emitInst(cs & " = call @__nim_str_cstr(" & v.reg & ")")
          argVal = cs
        else:
          argVal = cg.coerceScalar(v.reg, v.layout, pL)
        if isVaArg:
          var vaItem = typedCastOp(argVal, pL.pirTy)
          if pL.pirTy in ["i8", "i16"]:
            let ext = cabiExtAttr(pL)
            if ext.len > 0:
              if vaItem == argVal:
                vaItem = argVal & ": " & pL.pirTy & " " & ext
              else:
                vaItem = vaItem & " " & ext
          argRegs.add(vaItem)
        else:
          argRegs.add(argVal)

    if not isImport and fnTyp != nil and fnTyp.kind == tyProc and fnTyp.callConv == ccClosure:
      argRegs.add("null")

    let argList = argRegs.join(", ")
    if useSret:
      cg.w.emitInst("call " & fnSym & "(" & argList & ")")
      return PirVal(reg: sretSlot, typ: n.typ, layout: resL)
    elif resL.kind == ptkVoid:
      cg.w.emitInst("call " & fnSym & "(" & argList & ")")
      return PirVal(reg: "0", typ: n.typ, layout: resL)
    else:
      let r = cg.w.fresh("%cr")
      cg.w.emitInst(r & " = call " & fnSym & "(" & argList & ")")
      return PirVal(reg: r, typ: n.typ, layout: resL)

  # Indirect function pointer or closure call!
  let cv = cg.emitExpr(callee)
  let fnTyp = skipNimType(callee.typ)
  let isClosure = cv.layout.kind == ptkClosure
  let useCAbi = isCAbiProc(fnTyp, isImport = false)

  var fnPtr = cv.reg
  var envPtr = "null"
  if isClosure:
    fnPtr = cg.w.fresh("%cfn")
    let epOff = cg.emitPtrOffset(cv.reg, 8, "%cepo")
    envPtr = cg.w.fresh("%cenv")
    cg.w.emitInst(fnPtr & " = load.ptr " & cv.reg & ", align 8")
    cg.w.emitInst(envPtr & " = load.ptr " & epOff & ", align 8")

  var sigParams: seq[string] = @[]
  var argRegs: seq[string] = @[]
  var sretSlot = ""
  let useSret = resL.isAgg
  if useSret:
    sretSlot = cg.w.allocaBytes(max(1, resL.size), max(1, resL.align))
    cg.emitZeroSlot(sretSlot, resL)
    if useCAbi:
      sigParams.add("retbuf(" & cg.tc.getOrEmitPirType(n.typ) & ") noalias")
    else:
      sigParams.add("ptr noalias")
    argRegs.add(sretSlot)

  let paramCount = if fnTyp != nil and fnTyp.kind == tyProc: fnTyp.len - 1 else: 0
  for i in 1..<n.len:
    let argN = n[i]
    let pTyp = if i <= paramCount: fnTyp[i] else: argN.typ
    let pL = cg.tc.getLayout(pTyp)
    if pTyp != nil and pTyp.kind == tyVar:
      sigParams.add("ptr")
      let innerT = if pTyp.len > 0: skipNimType(pTyp.elementType) else: nil
      if innerT != nil and innerT.kind in {tyOpenArray, tyVarargs}:
        argRegs.add(cg.makeOpenArray(argN, if innerT.len > 0: innerT.elementType else: nil, forMut = true).reg)
      else:
        argRegs.add(cg.emitLValue(argN).addrReg)
    elif pL.kind == ptkOpenArray:
      if useCAbi:
        sigParams.add("byval(" & cg.tc.getOrEmitPirType(pTyp) & ")")
      else:
        sigParams.add("ptr")
      argRegs.add(cg.makeOpenArray(argN, pL.elemType).reg)
    elif pL.isAgg:
      if useCAbi:
        sigParams.add("byval(" & cg.tc.getOrEmitPirType(pTyp) & ")")
      else:
        sigParams.add("ptr")
      let v = cg.emitExpr(argN)
      if pL.kind == ptkClosure and v.layout.kind == ptkPtr:
        argRegs.add(cg.emitNullEnvClosure(v.reg))
      else:
        let tmp = cg.w.allocaBytes(max(1, pL.size), max(1, pL.align))
        cg.emitCopyVal(tmp, v, pL)
        argRegs.add(tmp)
    else:
      let ext = cabiExtAttr(pL)
      let pDecl = if ext.len > 0: pL.pirTy & " " & ext else: pL.pirTy
      sigParams.add(pDecl)
      let v = cg.emitExpr(argN)
      argRegs.add(cg.coerceScalar(v.reg, v.layout, pL))

  if isClosure:
    sigParams.add("ptr")
    argRegs.add(envPtr)

  let retStr = if useSret or resL.kind == ptkVoid: "void" else: resL.pirTy
  let retExt = if useSret or resL.kind == ptkVoid: "" else: cabiExtAttr(resL)
  let retExtStr = if retExt.len > 0: ", " & retExt else: ""
  let sigKey = "sig_" & sigParams.join("_") & "__" & retStr & (if retExt.len > 0: "_" & retExt else: "")
  let sigName = "@" & sanitizeIdent(sigKey)
  cg.w.emitDeclOnce(sigKey,
    ".sig " & sigName & " (" & sigParams.join(", ") & ") : " & retStr & ", cc \"c\"" & retExtStr)

  if useSret:
    cg.w.emitInst("call_indirect " & sigName & ", " & fnPtr & "(" & argRegs.join(", ") & ")")
    return PirVal(reg: sretSlot, typ: n.typ, layout: resL)
  elif resL.kind == ptkVoid:
    cg.w.emitInst("call_indirect " & sigName & ", " & fnPtr & "(" & argRegs.join(", ") & ")")
    return PirVal(reg: "0", typ: n.typ, layout: resL)
  else:
    let r = cg.w.fresh("%icr")
    cg.w.emitInst(r & " = call_indirect " & sigName & ", " & fnPtr & "(" & argRegs.join(", ") & ")")
    return PirVal(reg: r, typ: n.typ, layout: resL)

proc tryEvalCaseInt(n: PNode; outS: var int64; outU: var uint64): bool =
  if n == nil: return false
  case n.kind
  of nkCharLit, nkIntLit..nkInt64Lit:
    outS = n.intVal
    outU = cast[uint64](n.intVal)
    return true
  of nkUIntLit..nkUInt64Lit:
    outU = cast[uint64](n.intVal)
    outS = n.intVal
    return true
  of nkSym:
    if n.sym.kind == skEnumField:
      outS = int64(n.sym.position)
      outU = uint64(n.sym.position)
      return true
    if n.sym.kind == skConst:
      let cv = constValNode(n.sym)
      if cv != nil:
        return tryEvalCaseInt(cv, outS, outU)
    return false
  of nkConv, nkHiddenStdConv, nkHiddenSubConv:
    if n.len >= 2: return tryEvalCaseInt(n[1], outS, outU)
    return false
  of nkChckRange, nkChckRange64, nkPar:
    if n.len >= 1: return tryEvalCaseInt(n[0], outS, outU)
    return false
  else:
    return false

proc fitsSwitchSigned(bits: int; v: int64): bool {.inline.} =
  case bits
  of 8:  v >= -128'i64 and v <= 127'i64
  of 16: v >= -32768'i64 and v <= 32767'i64
  of 32: v >= -2147483648'i64 and v <= 2147483647'i64
  else:  true

proc fitsSwitchUnsigned(bits: int; u: uint64): bool {.inline.} =
  case bits
  of 8:  u <= 255'u64
  of 16: u <= 65535'u64
  of 32: u <= 4294967295'u64
  else:  true

proc signedOrderKey(v: int64): uint64 {.inline.} =
  cast[uint64](v) xor (1'u64 shl 63)

proc emitExpr(cg: PirCodegen; n: PNode): PirVal =
  if n == nil:
    return PirVal(reg: "0", typ: nil, layout: PirTypeLayout(kind: ptkVoid, pirTy: "void", size: 0, align: 1))

  let l = cg.tc.getLayout(n.typ)
  case n.kind
  of nkEmpty, nkNilLit:
    if l.isAgg:
      let sl = cg.w.allocaBytes(max(1, l.size), max(1, l.align))
      cg.emitZeroSlot(sl, l)
      return PirVal(reg: sl, typ: n.typ, layout: l)
    if l.kind == ptkPtr: return PirVal(reg: "null", typ: n.typ, layout: l)
    return PirVal(reg: "0", typ: n.typ, layout: l)

  of nkCharLit, nkIntLit..nkInt64Lit:
    if l.kind == ptkPtr:
      if n.intVal == 0: return PirVal(reg: "null", typ: n.typ, layout: l)
      let p = cg.w.fresh("%ip")
      cg.w.emitInst(p & " = inttoptr.ptr " & $n.intVal & ": " & cg.w.ptrIntTy())
      return PirVal(reg: p, typ: n.typ, layout: l)
    return PirVal(reg: $n.intVal, typ: n.typ, layout: l)

  of nkUIntLit..nkUInt64Lit:
    let u = cast[uint64](n.intVal)
    return PirVal(reg: $u, typ: n.typ, layout: l)

  of nkFloatLit..nkFloat128Lit:
    let fv = if l.pirTy == "f32": fmtF32Hex(n.floatVal) else: fmtF64Hex(n.floatVal)
    return PirVal(reg: fv, typ: n.typ, layout: l)

  of nkStrLit..nkTripleStrLit:
    if l.kind == ptkPtr:
      # cstring literal
      let cs = cg.w.internCStr(n.strVal)
      let r = cg.w.fresh("%cs")
      cg.w.emitInst(r & " = addr " & cs)
      return PirVal(reg: r, typ: n.typ, layout: l)
    return cg.emitStrLitVal(n.strVal, n.typ)

  of nkSym:
    let s = n.sym
    if sfImportc in s.flags and cg.isSystemLikeModule(s.owner):
      let cnm = extCSymName(s)
      if cnm in ["stdin", "stdout", "stderr"]:
        let r = cg.w.fresh("%std")
        cg.w.emitInst(r & " = call @__nim_get_" & cnm & "()")
        return PirVal(reg: r, typ: n.typ, layout: l)
    if s.kind == skEnumField:
      return PirVal(reg: $s.position, typ: n.typ, layout: l)
    if s.kind == skConst:
      let cval = constValNode(s)
      if cval != nil and cval.kind in nkLiterals + {nkNilLit}:
        let cv = cg.emitExpr(cval)
        if not l.isAgg:
          return PirVal(reg: cg.coerceScalar(cv.reg, cv.layout, l), typ: n.typ, layout: l)
        return cv
    if s.kind in {skProc, skFunc, skMethod, skConverter, skIterator}:
      let fnSym = if sfImportc in s.flags: cg.declareImportcExtern(s) else: cg.symPirName(s)
      if sfImportc notin s.flags: cg.queueProc(s)
      let r = cg.w.fresh("%fp")
      cg.w.emitInst(r & " = addr " & fnSym)
      if l.kind == ptkClosure:
        return PirVal(reg: cg.emitNullEnvClosure(r), typ: n.typ, layout: l)
      return PirVal(reg: r, typ: n.typ, layout: l)
    let k = symKey(s)
    if k in cg.locals and cg.locals[k].isVarParam:
      let lv = cg.locals[k]
      return PirVal(reg: lv.slot, typ: s.typ, layout: cg.tc.getLayout(s.typ))
    let lv = cg.emitLValue(n)
    return cg.emitLoadVal(lv.addrReg, lv.typ, lv.layout, lv.align)

  of nkClosure:
    var fnReg = ""
    if n[0].kind == nkSym and n[0].sym.kind in {skProc, skFunc, skMethod, skConverter, skIterator}:
      let fs = n[0].sym
      let fnSym = if sfImportc in fs.flags: cg.declareImportcExtern(fs) else: cg.symPirName(fs)
      if sfImportc notin fs.flags: cg.queueProc(fs)
      fnReg = cg.w.fresh("%cfp")
      cg.w.emitInst(fnReg & " = addr " & fnSym)
    else:
      let fnV = cg.emitExpr(n[0])
      if fnV.layout.kind == ptkClosure:
        fnReg = cg.w.fresh("%cfp")
        cg.w.emitInst(fnReg & " = load.ptr " & fnV.reg & ", align 8")
      else:
        fnReg = fnV.reg
    let envV = if n.len >= 2 and n[1].kind != nkNilLit: cg.emitExpr(n[1]).reg else: "null"
    return PirVal(reg: cg.emitClosurePair(fnReg, envV), typ: n.typ, layout: l)

  of nkLambda, nkDo:
    if n.len > namePos and n[namePos].kind == nkSym:
      let s = n[namePos].sym
      cg.queueProc(s)
      let r = cg.w.fresh("%lfn")
      cg.w.emitInst(r & " = addr " & cg.symPirName(s))
      if l.kind == ptkClosure:
        return PirVal(reg: cg.emitNullEnvClosure(r), typ: n.typ, layout: l)
      return PirVal(reg: r, typ: n.typ, layout: l)
    return PirVal(reg: "null", typ: n.typ, layout: l)

  of nkCall, nkCommand, nkInfix, nkPrefix, nkPostfix, nkCallStrLit, nkHiddenCallConv:
    return cg.emitCall(n)

  of nkDotExpr, nkCheckedFieldExpr:
    let lv = cg.emitLValue(n)
    return cg.emitLoadVal(lv.addrReg, lv.typ, lv.layout, lv.align)

  of nkBracketExpr:
    let res = cg.emitIndexAddr(n[0], n[1], forMut = false)
    let ft = if n.typ != nil: n.typ else: res.elemTyp
    let fl = if n.typ != nil: cg.tc.getLayout(n.typ) else: res.elemL
    return cg.emitLoadVal(res.addrReg, ft, fl, min(res.align, max(1, fl.align)))

  of nkDerefExpr, nkHiddenDeref:
    let pv = cg.emitExpr(n[0])
    return cg.emitLoadVal(pv.reg, n.typ, l)

  of nkAddr, nkHiddenAddr:
    let lv = cg.emitLValue(n[0])
    return PirVal(reg: lv.addrReg, typ: n.typ, layout: l)

  of nkStringToCString:
    let sv = cg.emitExpr(n[0])
    let r = cg.w.fresh("%cs")
    cg.w.emitInst(r & " = call @__nim_str_cstr(" & sv.reg & ")")
    return PirVal(reg: r, typ: n.typ, layout: l)

  of nkCStringToString:
    let cv = cg.emitExpr(n[0])
    let sl = cg.w.allocaBytes(16, 8)
    cg.w.emitInst("call @__nim_str_from_cstr(" & sl & ", " & cv.reg & ")")
    return PirVal(reg: sl, typ: n.typ, layout: l)

  of nkConv, nkHiddenStdConv, nkHiddenSubConv, nkChckRange, nkChckRangeF, nkChckRange64:
    let inner = if n.kind in {nkConv, nkHiddenStdConv, nkHiddenSubConv} and n.len >= 2: n[1] else: n[0]
    if l.kind == ptkOpenArray:
      return cg.makeOpenArray(inner, l.elemType)
    let v = cg.emitExpr(inner)
    if l.kind == ptkStr and v.layout.kind == ptkPtr:
      let sl = cg.w.allocaBytes(16, 8)
      cg.w.emitInst("call @__nim_str_from_cstr(" & sl & ", " & v.reg & ")")
      return PirVal(reg: sl, typ: n.typ, layout: l)
    if l.kind == ptkClosure and v.layout.kind == ptkPtr:
      return PirVal(reg: cg.emitNullEnvClosure(v.reg), typ: n.typ, layout: l)
    if l.kind == ptkPtr and v.layout.kind == ptkStr:
      let r = cg.w.fresh("%cs")
      cg.w.emitInst(r & " = call @__nim_str_cstr(" & v.reg & ")")
      return PirVal(reg: r, typ: n.typ, layout: l)
    if not l.isAgg and not v.layout.isAgg:
      return PirVal(reg: cg.coerceScalar(v.reg, v.layout, l), typ: n.typ, layout: l)
    return PirVal(reg: v.reg, typ: n.typ, layout: l)

  of nkCast:
    let v = cg.emitExpr(n[1])
    if l.kind == ptkVoid:
      return PirVal(reg: "0", typ: n.typ, layout: l)
    if l.isAgg and not v.layout.isAgg:
      # Scalar -> Aggregate via zeroed stack slot + store
      let sz = max(max(1, l.size), max(1, v.layout.size))
      let al = max(max(1, l.align), max(1, v.layout.align))
      let sl = cg.w.allocaBytes(sz, al)
      cg.w.emitInst("memset " & sl & ", 0, " & $sz & ", align " & $al)
      if v.layout.kind != ptkVoid:
        cg.w.emitInst("store." & v.layout.pirTy & " " & v.reg & ", " & sl & ", align " & $max(1, v.layout.align))
      return PirVal(reg: sl, typ: n.typ, layout: l)
    if not l.isAgg and v.layout.isAgg:
      # Aggregate -> Scalar via aligned/align-1 load (or zeroed temp slot if smaller)
      if v.layout.size >= l.size:
        let ldAl = min(max(1, l.align), max(1, v.layout.align))
        let r = cg.w.fresh("%ac")
        cg.w.emitInst(r & " = load." & l.pirTy & " " & v.reg & ", align " & $ldAl)
        return PirVal(reg: r, typ: n.typ, layout: l)
      else:
        let sz = max(1, l.size)
        let al = max(1, l.align)
        let sl = cg.w.allocaBytes(sz, al)
        cg.w.emitInst("memset " & sl & ", 0, " & $sz & ", align " & $al)
        if v.layout.size > 0:
          cg.w.emitInst("memcpy " & sl & ", " & v.reg & ", " & $v.layout.size & ", align 1")
        let r = cg.w.fresh("%ac")
        cg.w.emitInst(r & " = load." & l.pirTy & " " & sl & ", align " & $al)
        return PirVal(reg: r, typ: n.typ, layout: l)
    if l.isAgg and v.layout.isAgg:
      if v.layout.size >= l.size and v.layout.align >= l.align:
        return PirVal(reg: v.reg, typ: n.typ, layout: l)
      let sz = max(1, l.size)
      let al = max(1, l.align)
      let sl = cg.w.allocaBytes(sz, al)
      cg.w.emitInst("memset " & sl & ", 0, " & $sz & ", align " & $al)
      let cpSz = min(v.layout.size, l.size)
      if cpSz > 0:
        cg.w.emitInst("memcpy " & sl & ", " & v.reg & ", " & $cpSz & ", align 1")
      return PirVal(reg: sl, typ: n.typ, layout: l)
    if l.kind == ptkFloat or v.layout.kind == ptkFloat:
      let dstBits = if l.kind == ptkFloat: (if l.pirTy == "f32": 32 else: 64)
                    elif l.kind == ptkPtr: cg.w.ptrBytes * 8
                    else: intBits(l.pirTy)
      let srcBits = if v.layout.kind == ptkFloat: (if v.layout.pirTy == "f32": 32 else: 64)
                    elif v.layout.kind == ptkPtr: cg.w.ptrBytes * 8
                    else: intBits(v.layout.pirTy)
      if dstBits == srcBits and l.kind != ptkPtr and v.layout.kind != ptkPtr:
        if l.pirTy == v.layout.pirTy:
          let r = cg.w.fresh("%cp")
          cg.w.emitInst(r & " = copy." & l.pirTy & " " & v.reg)
          return PirVal(reg: r, typ: n.typ, layout: l)
        let r = cg.w.fresh("%bc")
        cg.w.emitInst(r & " = bitcast." & l.pirTy & " " & typedCastOp(v.reg, v.layout.pirTy))
        return PirVal(reg: r, typ: n.typ, layout: l)
      # Mismatched-width float <-> int/float/ptr via zeroed stack slot (bitwise reinterpretation)
      let sz = max(max(1, l.size), max(1, v.layout.size))
      let al = max(max(1, l.align), max(1, v.layout.align))
      let sl = cg.w.allocaBytes(sz, al)
      cg.w.emitInst("memset " & sl & ", 0, " & $sz & ", align " & $al)
      cg.w.emitInst("store." & v.layout.pirTy & " " & v.reg & ", " & sl & ", align " & $max(1, v.layout.align))
      let r = cg.w.fresh("%fc")
      cg.w.emitInst(r & " = load." & l.pirTy & " " & sl & ", align " & $max(1, l.align))
      return PirVal(reg: r, typ: n.typ, layout: l)
    if l.pirTy == v.layout.pirTy and l.kind != ptkVoid:
      let r = cg.w.fresh("%cp")
      cg.w.emitInst(r & " = copy." & l.pirTy & " " & v.reg)
      return PirVal(reg: r, typ: n.typ, layout: l)
    return PirVal(reg: cg.coerceScalar(v.reg, v.layout, l), typ: n.typ, layout: l)

  of nkObjUpConv, nkObjDownConv:
    let v = cg.emitExpr(n[0])
    return PirVal(reg: v.reg, typ: n.typ, layout: l)

  of nkObjConstr:
    let t = skipNimType(n.typ)
    let isRef = t != nil and t.kind in {tyRef, tyPtr}
    let objT = if isRef and t.len > 0: skipNimType(t.last) else: t
    let ol = cg.tc.getLayout(objT)
    var dstPtr = ""
    if isRef:
      var tiReg = "null"
      if ol.hasTypeHeader:
        let tiSym = cg.tc.getOrEmitTypeInfo(objT)
        tiReg = cg.w.fresh("%oti")
        cg.w.emitInst(tiReg & " = addr " & tiSym)
      dstPtr = cg.w.fresh("%ref")
      cg.w.emitInst(dstPtr & " = call @__nim_new_obj(" & $max(1, ol.size) & ", " & tiReg & ")")
    else:
      dstPtr = cg.w.allocaBytes(max(1, ol.size), max(1, ol.align))
      cg.emitZeroSlot(dstPtr, ol)
    if isRef and ol.nimType != nil and cg.tc.hasAnyTypeHeader(ol.nimType):
      cg.emitInitTypeHeaders(dstPtr, ol)
    for i in 1..<n.len:
      let it = n[i]
      if it.kind == nkExprColonExpr and it.len >= 2:
        let fsym = if it[0].kind == nkSym: it[0].sym else: nil
        let fname = if fsym != nil: fsym.name.s elif it[0].kind == nkIdent: it[0].ident.s else: ""
        let fi = ol.findField(fsym, fname)
        if fi >= 0:
          let f = ol.fields[fi]
          let fv = cg.emitExpr(it[1])
          let fp = cg.emitPtrOffset(dstPtr, f.offset, "%of")
          cg.emitCopyVal(fp, fv, cg.tc.getLayout(f.typ), min(max(1, ol.align), max(1, f.align)))
    return PirVal(reg: dstPtr, typ: n.typ, layout: l)

  of nkTupleConstr, nkPar:
    if n.kind == nkPar and n.len == 1 and l.kind != ptkTuple:
      return cg.emitExpr(n[0])
    let sl = cg.w.allocaBytes(max(1, l.size), max(1, l.align))
    cg.emitZeroSlot(sl, l)
    for i in 0..<min(n.len, l.fields.len):
      let it = if n[i].kind == nkExprColonExpr: n[i][1] else: n[i]
      let f = l.fields[i]
      let fv = cg.emitExpr(it)
      let fp = cg.emitPtrOffset(sl, f.offset, "%tf")
      cg.emitCopyVal(fp, fv, cg.tc.getLayout(f.typ))
    return PirVal(reg: sl, typ: n.typ, layout: l)

  of nkBracket:
    if l.kind == ptkSeq:
      let sl = cg.w.allocaBytes(16, 8)
      let el = cg.tc.getLayout(l.elemType)
      cg.w.emitInst("call @__nim_seq_new(" & sl & ", " & $n.len & ", " & $max(1, el.size) & ")")
      if n.len > 0:
        let dp = cg.w.fresh("%bd")
        cg.w.emitInst(dp & " = call @__nim_seq_data(" & sl & ")")
        for i in 0..<n.len:
          let ev = cg.emitExpr(n[i])
          let ep = cg.emitPtrOffset(dp, i * max(1, el.size), "%be")
          cg.emitCopyVal(ep, ev, el)
      return PirVal(reg: sl, typ: n.typ, layout: l)
    # Fixed array constructor
    let sl = cg.w.allocaBytes(max(1, l.size), max(1, l.align))
    cg.emitZeroSlot(sl, l)
    let el = cg.tc.getLayout(l.elemType)
    for i in 0..<n.len:
      let ev = cg.emitExpr(n[i])
      let ep = cg.emitPtrOffset(sl, i * max(1, el.size), "%ae")
      cg.emitCopyVal(ep, ev, el)
    return PirVal(reg: sl, typ: n.typ, layout: l)

  of nkCurly:
    # Set constructor { a, b..c, ... }
    if l.kind == ptkSmallSet:
      let pty = l.pirTy
      var acc = "0"
      for it in n:
        if it.kind == nkRange:
          let lo = cg.toI64(cg.emitExpr(it[0]))
          let hi = cg.toI64(cg.emitExpr(it[1]))
          let slAcc = cg.w.allocaBytes(l.size, l.align)
          let slIdx = cg.w.allocaBytes(8, 8)
          cg.w.emitInst("store." & pty & " " & acc & ", " & slAcc & ", align " & $l.align)
          cg.w.emitInst("store.i64 " & lo & ", " & slIdx & ", align 8")
          let lH = cg.w.fresh("srh")
          let lB = cg.w.fresh("srb")
          let lE = cg.w.fresh("sre")
          cg.w.emitTerm("jmp " & lH)
          cg.w.emitLabel(lH)
          let curI = cg.w.fresh("%sri")
          let ok   = cg.w.fresh("%sro")
          cg.w.emitInst(curI & " = load.i64 " & slIdx & ", align 8")
          cg.w.emitInst(ok & " = cmp_le_s.i64 " & curI & ", " & hi)
          cg.w.emitTerm("br " & ok & ", " & lB & ", " & lE)
          cg.w.emitLabel(lB)
          let sm = cg.emitSmallSetMask(curI, l)
          let ca = cg.w.fresh("%srca")
          let na = cg.w.fresh("%srna")
          cg.w.emitInst(ca & " = load." & pty & " " & slAcc & ", align " & $l.align)
          cg.w.emitInst(na & " = or." & pty & " " & ca & ", " & sm.mask)
          cg.w.emitInst("store." & pty & " " & na & ", " & slAcc & ", align " & $l.align)
          let ni = cg.w.fresh("%srni")
          cg.w.emitInst(ni & " = add.i64 " & curI & ", 1")
          cg.w.emitInst("store.i64 " & ni & ", " & slIdx & ", align 8")
          cg.w.emitTerm("jmp " & lH)
          cg.w.emitLabel(lE)
          acc = cg.w.fresh("%srf")
          cg.w.emitInst(acc & " = load." & pty & " " & slAcc & ", align " & $l.align)
        else:
          let idx = cg.toI64(cg.emitExpr(it))
          let sm = cg.emitSmallSetMask(idx, l)
          let na = cg.w.fresh("%sna")
          cg.w.emitInst(na & " = or." & pty & " " & acc & ", " & sm.mask)
          acc = na
      return PirVal(reg: acc, typ: n.typ, layout: l)
    else:
      let sl = cg.w.allocaBytes(l.size, 8)
      cg.emitZeroSlot(sl, l)
      for it in n:
        if it.kind == nkRange:
          let lo = cg.toI64(cg.emitExpr(it[0]))
          let hi = cg.toI64(cg.emitExpr(it[1]))
          let slIdx = cg.w.allocaBytes(8, 8)
          cg.w.emitInst("store.i64 " & lo & ", " & slIdx & ", align 8")
          let lH = cg.w.fresh("lsrh")
          let lB = cg.w.fresh("lsrb")
          let lE = cg.w.fresh("lsre")
          cg.w.emitTerm("jmp " & lH)
          cg.w.emitLabel(lH)
          let curI = cg.w.fresh("%lsri")
          let ok   = cg.w.fresh("%lsro")
          cg.w.emitInst(curI & " = load.i64 " & slIdx & ", align 8")
          cg.w.emitInst(ok & " = cmp_le_s.i64 " & curI & ", " & hi)
          cg.w.emitTerm("br " & ok & ", " & lB & ", " & lE)
          cg.w.emitLabel(lB)
          var adj = curI
          if l.firstOrd != 0:
            adj = cg.w.fresh("%lsra")
            cg.w.emitInst(adj & " = sub.i64 " & curI & ", " & $l.firstOrd)
          cg.w.emitInst("call @__nim_set_incl(" & sl & ", " & adj & ", " & $l.size & ")")
          let ni = cg.w.fresh("%lsrni")
          cg.w.emitInst(ni & " = add.i64 " & curI & ", 1")
          cg.w.emitInst("store.i64 " & ni & ", " & slIdx & ", align 8")
          cg.w.emitTerm("jmp " & lH)
          cg.w.emitLabel(lE)
        else:
          var idx = cg.toI64(cg.emitExpr(it))
          if l.firstOrd != 0:
            let adj = cg.w.fresh("%lsa")
            cg.w.emitInst(adj & " = sub.i64 " & idx & ", " & $l.firstOrd)
            idx = adj
          cg.w.emitInst("call @__nim_set_incl(" & sl & ", " & idx & ", " & $l.size & ")")
      return PirVal(reg: sl, typ: n.typ, layout: l)

  of nkStmtListExpr:
    if l.kind == ptkVoid:
      for c in n: cg.emitStmt(c)
      return PirVal(reg: "0", typ: n.typ, layout: l)
    for i in 0..<(n.len - 1): cg.emitStmt(n[i])
    return cg.emitExpr(n[^1])

  of nkIfExpr, nkIfStmt:
    let hasRes = l.kind != ptkVoid
    let resSlot = if hasRes: cg.w.allocaBytes(max(1, l.size), max(1, l.align)) else: ""
    if hasRes: cg.emitZeroSlot(resSlot, l)
    let lEnd = cg.w.fresh("ifend")
    for br in n:
      if br.kind in {nkElifBranch, nkElifExpr}:
        let lThen = cg.w.fresh("ifth")
        let lNext = cg.w.fresh("ifnx")
        let cv = cg.emitExpr(br[0])
        let b1 = cg.toBoolI1(cv)
        cg.w.emitTerm("br " & b1 & ", " & lThen & ", " & lNext)
        cg.w.emitLabel(lThen)
        if hasRes:
          let bv = cg.emitExpr(br[1])
          if not cg.w.isTerminated():
            cg.emitCopyVal(resSlot, bv, l)
        else:
          cg.emitStmt(br[1])
        cg.w.emitFallthrough(lEnd)
        cg.w.emitLabel(lNext)
      elif br.kind in {nkElse, nkElseExpr}:
        if hasRes:
          let bv = cg.emitExpr(br[0])
          if not cg.w.isTerminated():
            cg.emitCopyVal(resSlot, bv, l)
        else:
          cg.emitStmt(br[0])
        cg.w.emitFallthrough(lEnd)
    cg.w.emitFallthrough(lEnd)
    cg.w.emitLabel(lEnd)
    if hasRes: return cg.emitLoadVal(resSlot, n.typ, l)
    return PirVal(reg: "0", typ: n.typ, layout: l)

  of nkCaseStmt:
    let hasRes = l.kind != ptkVoid
    let resSlot = if hasRes: cg.w.allocaBytes(max(1, l.size), max(1, l.align)) else: ""
    if hasRes: cg.emitZeroSlot(resSlot, l)
    let scrut = cg.emitExpr(n[0])
    let lEnd = cg.w.fresh("csend")

    # Attempt native PIR `switch.<I>` with `.case` and `.range_s`/`.range_u` for
    # integer / enum / char / bool scrutinees when all arms are disjoint compile-time constants.
    var useSwitch = scrut.layout.kind in {ptkSInt, ptkUInt, ptkChar, ptkBool} and
                    scrut.layout.pirTy in ["i8", "i16", "i32", "i64"]
    type SwEntry = object
      isRange: bool
      loStr: string
      hiStr: string
      branchIdx: int
    var swEntries: seq[SwEntry] = @[]
    var swIntervals: seq[tuple[lo, hi: uint64]] = @[]
    var elseIdx = -1
    let swBits = intBits(scrut.layout.pirTy)
    let swSigned = scrut.layout.isSigned

    if useSwitch:
      for i in 1..<n.len:
        let br = n[i]
        if br.kind == nkOfBranch:
          for j in 0..<(br.len - 1):
            let ch = br[j]
            if ch.kind == nkRange:
              var loS, hiS: int64
              var loU, hiU: uint64
              if not tryEvalCaseInt(ch[0], loS, loU) or not tryEvalCaseInt(ch[1], hiS, hiU):
                useSwitch = false
                break
              if swSigned:
                if not fitsSwitchSigned(swBits, loS) or not fitsSwitchSigned(swBits, hiS):
                  useSwitch = false
                  break
                if loS > hiS: continue # empty range never matches
                if loS == hiS:
                  swEntries.add(SwEntry(isRange: false, loStr: $loS, branchIdx: i))
                else:
                  swEntries.add(SwEntry(isRange: true, loStr: $loS, hiStr: $hiS, branchIdx: i))
                swIntervals.add((lo: signedOrderKey(loS), hi: signedOrderKey(hiS)))
              else:
                if loS < 0 and ch[0].kind notin nkUIntLit..nkUInt64Lit:
                  useSwitch = false
                  break
                if hiS < 0 and ch[1].kind notin nkUIntLit..nkUInt64Lit:
                  useSwitch = false
                  break
                if not fitsSwitchUnsigned(swBits, loU) or not fitsSwitchUnsigned(swBits, hiU):
                  useSwitch = false
                  break
                if loU > hiU: continue # empty range never matches
                if loU == hiU:
                  swEntries.add(SwEntry(isRange: false, loStr: $loU, branchIdx: i))
                else:
                  swEntries.add(SwEntry(isRange: true, loStr: $loU, hiStr: $hiU, branchIdx: i))
                swIntervals.add((lo: loU, hi: hiU))
            else:
              var vS: int64
              var vU: uint64
              if not tryEvalCaseInt(ch, vS, vU):
                useSwitch = false
                break
              if swSigned:
                if not fitsSwitchSigned(swBits, vS):
                  useSwitch = false
                  break
                swEntries.add(SwEntry(isRange: false, loStr: $vS, branchIdx: i))
                let k = signedOrderKey(vS)
                swIntervals.add((lo: k, hi: k))
              else:
                if vS < 0 and ch.kind notin nkUIntLit..nkUInt64Lit:
                  useSwitch = false
                  break
                if not fitsSwitchUnsigned(swBits, vU):
                  useSwitch = false
                  break
                swEntries.add(SwEntry(isRange: false, loStr: $vU, branchIdx: i))
                swIntervals.add((lo: vU, hi: vU))
          if not useSwitch: break
        elif br.kind == nkElse:
          elseIdx = i

      if useSwitch and swIntervals.len > 1:
        swIntervals.sort(proc(a, b: tuple[lo, hi: uint64]): int =
          if a.lo < b.lo: -1 elif a.lo > b.lo: 1 else: 0)
        for k in 1..<swIntervals.len:
          if swIntervals[k].lo <= swIntervals[k - 1].hi:
            useSwitch = false
            break

    if useSwitch:
      var branchLbls = newSeq[string](n.len)
      for i in 1..<n.len:
        if n[i].kind == nkOfBranch:
          branchLbls[i] = cg.w.fresh("cshit")
      let lDef = if elseIdx >= 0: cg.w.fresh("csdef") else: lEnd
      cg.w.beginSwitch(scrut.layout.pirTy, scrut.reg, lDef)
      for e in swEntries:
        if e.isRange:
          cg.w.emitSwitchRange(swSigned, e.loStr, e.hiStr, branchLbls[e.branchIdx])
        else:
          cg.w.emitSwitchCase(e.loStr, branchLbls[e.branchIdx])
      cg.w.endSwitch()

      for i in 1..<n.len:
        let br = n[i]
        if br.kind == nkOfBranch:
          cg.w.emitLabel(branchLbls[i])
          if hasRes:
            let bv = cg.emitExpr(br[^1])
            if not cg.w.isTerminated(): cg.emitCopyVal(resSlot, bv, l)
          else:
            cg.emitStmt(br[^1])
          cg.w.emitFallthrough(lEnd)
      if elseIdx >= 0:
        cg.w.emitLabel(lDef)
        let br = n[elseIdx]
        if hasRes:
          let bv = cg.emitExpr(br[0])
          if not cg.w.isTerminated(): cg.emitCopyVal(resSlot, bv, l)
        else:
          cg.emitStmt(br[0])
        cg.w.emitFallthrough(lEnd)
      cg.w.emitLabel(lEnd)
      if hasRes: return cg.emitLoadVal(resSlot, n.typ, l)
      return PirVal(reg: "0", typ: n.typ, layout: l)

    # Fallback compare-branch chain (string cases, dynamic ranges, etc.)
    for i in 1..<n.len:
      let br = n[i]
      if br.kind == nkOfBranch:
        let lHit = cg.w.fresh("cshit")
        let lNxt = cg.w.fresh("csnxt")
        for j in 0..<(br.len - 1):
          let ch = br[j]
          let lTry = cg.w.fresh("cstry")
          if ch.kind == nkRange:
            let s64 = cg.toI64(scrut)
            let lo  = cg.toI64(cg.emitExpr(ch[0]))
            let hi  = cg.toI64(cg.emitExpr(ch[1]))
            let c1  = cg.w.fresh("%cr1")
            let c2  = cg.w.fresh("%cr2")
            let ok  = cg.w.fresh("%cro")
            let geOp = if scrut.layout.isSigned: "cmp_ge_s.i64 " else: "cmp_ge_u.i64 "
            let leOp = if scrut.layout.isSigned: "cmp_le_s.i64 " else: "cmp_le_u.i64 "
            cg.w.emitInst(c1 & " = " & geOp & s64 & ", " & lo)
            cg.w.emitInst(c2 & " = " & leOp & s64 & ", " & hi)
            cg.w.emitInst(ok & " = and.i8 " & c1 & ", " & c2)
            cg.w.emitTerm("br " & ok & ", " & lHit & ", " & lTry)
          elif scrut.layout.kind == ptkStr:
            let cv = cg.emitExpr(ch)
            let eq = cg.w.fresh("%cse")
            let ok = cg.w.fresh("%cso")
            cg.w.emitInst(eq & " = call @__nim_str_eq(" & scrut.reg & ", " & cv.reg & ")")
            cg.w.emitInst(ok & " = cmp_ne.i8 " & eq & ", 0")
            cg.w.emitTerm("br " & ok & ", " & lHit & ", " & lTry)
          else:
            let s64 = cg.toI64(scrut)
            let cv  = cg.toI64(cg.emitExpr(ch))
            let ok  = cg.w.fresh("%cso")
            cg.w.emitInst(ok & " = cmp_eq.i64 " & s64 & ", " & cv)
            cg.w.emitTerm("br " & ok & ", " & lHit & ", " & lTry)
          cg.w.emitLabel(lTry)
        cg.w.emitTerm("jmp " & lNxt)
        cg.w.emitLabel(lHit)
        if hasRes:
          let bv = cg.emitExpr(br[^1])
          if not cg.w.isTerminated(): cg.emitCopyVal(resSlot, bv, l)
        else:
          cg.emitStmt(br[^1])
        cg.w.emitFallthrough(lEnd)
        cg.w.emitLabel(lNxt)
      elif br.kind == nkElse:
        if hasRes:
          let bv = cg.emitExpr(br[0])
          if not cg.w.isTerminated(): cg.emitCopyVal(resSlot, bv, l)
        else:
          cg.emitStmt(br[0])
        cg.w.emitFallthrough(lEnd)
    cg.w.emitFallthrough(lEnd)
    cg.w.emitLabel(lEnd)
    if hasRes: return cg.emitLoadVal(resSlot, n.typ, l)
    return PirVal(reg: "0", typ: n.typ, layout: l)

  of nkBlockExpr, nkBlockStmt:
    let hasRes = l.kind != ptkVoid
    let resSlot = if hasRes: cg.w.allocaBytes(max(1, l.size), max(1, l.align)) else: ""
    if hasRes: cg.emitZeroSlot(resSlot, l)
    let lEnd = cg.w.fresh("blkend")
    let bsym = if n[0].kind == nkSym: n[0].sym else: nil
    cg.blocks.add(BlockTarget(sym: bsym, breakLbl: lEnd, contLbl: "", resSlot: resSlot, finallyDepth: cg.finallyStack.len))
    if hasRes:
      let bv = cg.emitExpr(n[1])
      if not cg.w.isTerminated(): cg.emitCopyVal(resSlot, bv, l)
    else:
      cg.emitStmt(n[1])
    discard cg.blocks.pop()
    cg.w.emitFallthrough(lEnd)
    cg.w.emitLabel(lEnd)
    if hasRes: return cg.emitLoadVal(resSlot, n.typ, l)
    return PirVal(reg: "0", typ: n.typ, layout: l)

  of nkWhen:
    # Runtime branch for `when nimvm:` (nkElse / nkElseExpr)
    for br in n:
      if br.kind in {nkElse, nkElseExpr} and br.len > 0:
        if l.kind != ptkVoid:
          return cg.emitExpr(br[0])
        cg.emitStmt(br[0])
        return PirVal(reg: "0", typ: n.typ, layout: l)
    return PirVal(reg: "0", typ: n.typ, layout: l)

  of nkBreakState:
    var envPtr = "null"
    if n.len >= 1:
      if n[0].kind == nkClosure and n[0].len >= 2:
        envPtr = cg.emitExpr(n[0][1]).reg
      else:
        let cv = cg.emitExpr(n[0])
        if cv.layout.kind == ptkClosure:
          let ep = cg.emitPtrOffset(cv.reg, 8, "%bsep")
          envPtr = cg.w.fresh("%bsenv")
          cg.w.emitInst(envPtr & " = load.ptr " & ep & ", align 8")
        else:
          envPtr = cv.reg
    let boolL = PirTypeLayout(kind: ptkBool, pirTy: "i8", size: 1, align: 1)
    let sl = cg.w.allocaBytes(1, 1)
    cg.w.emitInst("store.i8 1, " & sl & ", align 1")
    let isN = cg.w.fresh("%bsn")
    let lChk = cg.w.fresh("bschk")
    let lDn = cg.w.fresh("bsdn")
    cg.w.emitInst(isN & " = cmp_eq.ptr " & envPtr & ", null")
    cg.w.emitTerm("br " & isN & ", " & lDn & ", " & lChk)
    cg.w.emitLabel(lChk)
    let stPtr = cg.emitPtrOffset(envPtr, cg.w.ptrBytes, "%bstp")
    let stVal = cg.w.fresh("%bst")
    let done = cg.w.fresh("%bsok")
    let pInt = cg.w.ptrIntTy()
    cg.w.emitInst(stVal & " = load." & pInt & " " & stPtr & ", align " & $cg.w.ptrBytes)
    cg.w.emitInst(done & " = cmp_lt_s." & pInt & " " & stVal & ", 0")
    cg.w.emitInst("store.i8 " & done & ", " & sl & ", align 1")
    cg.w.emitFallthrough(lDn)
    cg.w.emitLabel(lDn)
    let r = cg.w.fresh("%bsr")
    cg.w.emitInst(r & " = load.i8 " & sl & ", align 1")
    return PirVal(reg: r, typ: n.typ, layout: boolL)

  of nkTryStmt, nkHiddenTryStmt:
    let hasRes = l.kind != ptkVoid
    let resSlot = if hasRes: cg.w.allocaBytes(max(1, l.size), max(1, l.align)) else: ""
    if hasRes: cg.emitZeroSlot(resSlot, l)

    var exceptBranches: seq[PNode] = @[]
    var finallyNode: PNode = nil
    for i in 1..<n.len:
      if n[i].kind == nkExceptBranch: exceptBranches.add(n[i])
      elif n[i].kind == nkFinally: finallyNode = n[i][0]

    let frameSlot = cg.w.allocaBytes(768, 16)
    let exFrameSlot = if finallyNode != nil and exceptBranches.len > 0: cg.w.allocaBytes(768, 16) else: ""
    let pendingExcSlot = cg.w.allocaBytes(cg.w.ptrBytes, cg.w.ptrBytes)
    cg.w.emitInst("store.ptr null, " & pendingExcSlot & ", align " & $cg.w.ptrBytes)
    let jb = cg.w.fresh("%jb")
    let sj = cg.w.fresh("%sj")
    let isExc = cg.w.fresh("%ise")
    let lTry = cg.w.fresh("try_b")
    let lExc = cg.w.fresh("try_e")
    let lUnmatched = cg.w.fresh("try_u")
    let lFin = cg.w.fresh("try_f")
    cg.w.emitInst(jb & " = call @__nim_exc_push(" & frameSlot & ")")
    cg.w.emitInst(sj & " = call @__pir_setjmp(" & jb & ")")
    cg.w.emitInst(isExc & " = cmp_ne.i32 " & sj & ", 0")
    cg.w.emitTerm("br " & isExc & ", " & lExc & ", " & lTry)

    cg.w.emitLabel(lTry)
    cg.finallyStack.add((finNode: finallyNode, popExc: true, clearExc: false))
    if hasRes:
      let tv = cg.emitExpr(n[0])
      if not cg.w.isTerminated(): cg.emitCopyVal(resSlot, tv, l)
    else:
      cg.emitStmt(n[0])
    discard cg.finallyStack.pop()
    if not cg.w.isTerminated():
      cg.w.emitInst("call @__nim_exc_pop()")
    cg.w.emitFallthrough(lFin)

    cg.w.emitLabel(lExc)
    if exceptBranches.len > 0:
      for eb in exceptBranches:
        let lHit = cg.w.fresh("exhit")
        let lNxt = cg.w.fresh("exnxt")
        if eb.len == 1:
          # Catch-all `except:`
          cg.w.emitTerm("jmp " & lHit)
        else:
          for j in 0..<(eb.len - 1):
            var targetN = eb[j]
            if targetN.kind == nkInfix and targetN.len >= 3:
              # `except FooError as e:`
              targetN = targetN[1]
            var tt = targetN.typ
            if tt != nil and tt.kind == tyTypeDesc and tt.len > 0: tt = tt[0]
            let tiSym = cg.tc.getOrEmitTypeInfo(tt)
            let tiReg = cg.w.fresh("%eti")
            let ok8   = cg.w.fresh("%eok8")
            let ok1   = cg.w.fresh("%eok1")
            let lTryN = cg.w.fresh("extry")
            cg.w.emitInst(tiReg & " = addr " & tiSym)
            cg.w.emitInst(ok8 & " = call @__nim_exc_is(" & tiReg & ")")
            cg.w.emitInst(ok1 & " = cmp_ne.i8 " & ok8 & ", 0")
            cg.w.emitTerm("br " & ok1 & ", " & lHit & ", " & lTryN)
            cg.w.emitLabel(lTryN)
          cg.w.emitTerm("jmp " & lNxt)
        cg.w.emitLabel(lHit)
        if finallyNode != nil:
          # Protect except body so raising inside except still runs finally before propagating!
          let ejb = cg.w.fresh("%ejb")
          let esj = cg.w.fresh("%esj")
          let eise = cg.w.fresh("%eise")
          let lExBody = cg.w.fresh("exbdy")
          cg.w.emitInst(ejb & " = call @__nim_exc_push(" & exFrameSlot & ")")
          cg.w.emitInst(esj & " = call @__pir_setjmp(" & ejb & ")")
          cg.w.emitInst(eise & " = cmp_ne.i32 " & esj & ", 0")
          cg.w.emitTerm("br " & eise & ", " & lUnmatched & ", " & lExBody)
          cg.w.emitLabel(lExBody)
        cg.w.emitInst("call @__nim_exc_enter()")
        # Bind `as e` variable if present (handles both `except E as e:` and `except E1, E2 as e:`)
        for j in 0..<(eb.len - 1):
          if eb[j].kind == nkInfix and eb[j].len >= 3 and eb[j][2].kind == nkSym:
            let esym = eb[j][2].sym
            let el = cg.tc.getLayout(esym.typ)
            let esl = cg.w.allocaBytes(max(1, el.size), max(1, el.align))
            cg.emitDbgLocalVar(esym, esl, el)
            let curE = cg.w.fresh("%cure")
            cg.w.emitInst(curE & " = call @__nim_exc_current()")
            cg.w.emitInst("store.ptr " & curE & ", " & esl & ", align 8")
            cg.locals[symKey(esym)] = LocalVar(slot: esl, typ: esym.typ, layout: el)
            break
        cg.finallyStack.add((finNode: finallyNode, popExc: finallyNode != nil, clearExc: true))
        if hasRes:
          let ev = cg.emitExpr(eb[^1])
          if not cg.w.isTerminated(): cg.emitCopyVal(resSlot, ev, l)
        else:
          cg.emitStmt(eb[^1])
        discard cg.finallyStack.pop()
        if not cg.w.isTerminated():
          if finallyNode != nil:
            cg.w.emitInst("call @__nim_exc_pop()")
          cg.w.emitInst("call @__nim_exc_clear()")
        cg.w.emitFallthrough(lFin)
        cg.w.emitLabel(lNxt)
      cg.w.emitTerm("jmp " & lUnmatched)
    else:
      cg.w.emitTerm("jmp " & lUnmatched)

    # Save pending exception object in per-try local slot so inner try/except inside
    # finally cannot clobber the outer propagating exception.
    cg.w.emitLabel(lUnmatched)
    let curPending = cg.w.fresh("%pexc")
    cg.w.emitInst(curPending & " = call @__nim_exc_current()")
    cg.w.emitInst("store.ptr " & curPending & ", " & pendingExcSlot & ", align " & $cg.w.ptrBytes)
    cg.w.emitTerm("jmp " & lFin)

    cg.w.emitLabel(lFin)
    if finallyNode != nil:
      cg.emitStmt(finallyNode)
    if not cg.w.isTerminated():
      let pe = cg.w.fresh("%rer")
      let rb = cg.w.fresh("%rerb")
      let lRer = cg.w.fresh("tryrer")
      let lOut = cg.w.fresh("tryout")
      cg.w.emitInst(pe & " = load.ptr " & pendingExcSlot & ", align " & $cg.w.ptrBytes)
      cg.w.emitInst(rb & " = cmp_ne.ptr " & pe & ", null")
      cg.w.emitTerm("br " & rb & ", " & lRer & ", " & lOut)
      cg.w.emitLabel(lRer)
      cg.w.emitInst("call @__nim_exc_raise(" & pe & ")")
      cg.w.emitTerm("unreachable")
      cg.w.emitLabel(lOut)
    if hasRes and not cg.w.isTerminated():
      return cg.emitLoadVal(resSlot, n.typ, l)
    return PirVal(reg: "0", typ: n.typ, layout: l)

  else:
    return PirVal(reg: "0", typ: n.typ, layout: l)

proc runFinalliesDownTo(cg: PirCodegen; targetDepth: int) =
  if cg.finallyStack.len <= targetDepth: return
  let saved = cg.finallyStack
  var i = saved.high
  while i >= targetDepth:
    let f = saved[i]
    cg.finallyStack = saved[0..<i]
    if f.popExc:
      cg.w.emitInst("call @__nim_exc_pop()")
    if f.clearExc:
      cg.w.emitInst("call @__nim_exc_clear()")
    if f.finNode != nil:
      cg.emitStmt(f.finNode)
    if cg.w.isTerminated():
      break
    dec i
  cg.finallyStack = saved

proc runDefers(cg: PirCodegen) =
  cg.runFinalliesDownTo(0)
  if cg.w.isTerminated(): return
  let savedDefers = cg.deferStack
  for i in countdown(savedDefers.high, 0):
    for j in countdown(savedDefers[i].high, 0):
      cg.deferStack = savedDefers[0..<i]
      if j > 0:
        cg.deferStack.add(savedDefers[i][0..<j])
      cg.emitStmt(savedDefers[i][j])
      if cg.w.isTerminated():
        cg.deferStack = savedDefers
        return
  cg.deferStack = savedDefers

proc emitReturnFromCurProc(cg: PirCodegen) =
  cg.runDefers()
  if cg.w.isTerminated(): return
  if cg.curUsesSret or cg.curRetLayout == nil or cg.curRetLayout.kind == ptkVoid:
    cg.w.emitTerm("ret")
  else:
    let v = cg.emitLoadVal(cg.curResultSlot, nil, cg.curResultLayout)
    cg.w.emitTerm("ret " & v.reg)

proc emitVarDecl(cg: PirCodegen; sym: PSym; initNode: PNode; isGlobal: bool) =
  let l = cg.tc.getLayout(sym.typ)
  var slot = ""
  var gsym = ""
  if isGlobal:
    gsym = cg.getOrEmitGlobal(sym)
    slot = cg.w.fresh("%ga")
    cg.w.emitInst(slot & " = addr " & gsym)
  else:
    slot = cg.w.allocaBytes(max(1, l.size), max(1, l.align))
    cg.emitDbgLocalVar(sym, slot, l)
    cg.locals[symKey(sym)] = LocalVar(slot: slot, typ: sym.typ, layout: l)

  let doInit = proc() =
    if initNode != nil and initNode.kind != nkEmpty:
      let iv = cg.emitExpr(initNode)
      cg.emitCopyVal(slot, iv, l)
    else:
      cg.emitZeroSlot(slot, l)

  if isGlobal and cg.curProc != nil:
    # `var x {.global.} = init` inside a proc must initialize only once!
    cg.emitInitOnce(gsym, doInit)
  else:
    doInit()

proc emitStmt(cg: PirCodegen; n: PNode) =
  if n == nil or cg.w.isTerminated(): return
  if cg.debugInfo and n.info.line > 0'u16:
    let path = toFullPath(cg.graph.config, n.info)
    if path.len > 0:
      let fid = cg.w.registerFile(path)
      cg.w.emitLoc(fid, int(n.info.line), int(n.info.col) + 1)

  case n.kind
  of nkEmpty, nkCommentStmt, nkTypeSection, nkImportStmt, nkImportExceptStmt,
     nkFromStmt, nkExportStmt, nkExportExceptStmt, nkTemplateDef, nkMacroDef,
     nkIncludeStmt, nkMixinStmt, nkBindStmt, nkPragma, nkStaticStmt:
    discard

  of nkProcDef, nkFuncDef, nkMethodDef, nkConverterDef, nkIteratorDef:
    if n.len > namePos and n[namePos].kind == nkSym:
      let sym = n[namePos].sym
      if sfExportc in sym.flags:
        cg.queueProc(sym)

  of nkStmtList, nkStmtListExpr:
    for c in n: cg.emitStmt(c)

  of nkPragmaBlock:
    if n.len >= 2: cg.emitStmt(n[^1])

  of nkWhen:
    for br in n:
      if br.kind in {nkElse, nkElseExpr} and br.len > 0:
        cg.emitStmt(br[0])
        break

  of nkState:
    if n.len >= 1:
      let lbl = if n[0].kind == nkIntLit: "STATE" & $n[0].intVal
                elif n[0].kind == nkStrLit: sanitizeIdent(n[0].strVal)
                else: "STATE0"
      cg.w.emitFallthrough(lbl)
      cg.w.emitLabel(lbl)

  of nkGotoState:
    if n.len >= 1:
      let stV = cg.emitExpr(n[0])
      var maxState = toInt64(lastOrd(cg.graph.config, n[0].typ))
      if n.len >= 2 and n[1].kind == nkIntLit:
        maxState = n[1].intVal
      let prefix = if n.len >= 3 and n[2].kind == nkStrLit: sanitizeIdent(n[2].strVal)
                   else: "STATE"
      let lRet = cg.w.fresh("gst_ret")
      let lAfter = cg.w.fresh("gst_end")
      let stTy = if stV.layout.pirTy in ["i8", "i16", "i32", "i64"]: stV.layout.pirTy else: "i64"
      let stReg = if stV.layout.pirTy == stTy: stV.reg else: cg.toI64(stV)
      cg.w.beginSwitch(stTy, stReg, lAfter)
      cg.w.emitSwitchCase("-1", lRet)
      for idx in 0'i64..maxState:
        cg.w.emitSwitchCase($idx, prefix & $idx)
      cg.w.endSwitch()
      cg.w.emitLabel(lRet)
      cg.emitReturnFromCurProc()
      cg.w.emitLabel(lAfter)

  of nkVarSection, nkLetSection, nkConstSection:
    let isGlob = cg.curProc == nil
    for def in n:
      if def.kind in {nkIdentDefs, nkConstDef}:
        let initN = def[^1]
        for i in 0..<(def.len - 2):
          var lhs = def[i]
          if lhs.kind == nkPragmaExpr and lhs.len > 0:
            lhs = lhs[0]
          if lhs.kind == nkSym:
            let sym = lhs.sym
            if sfImportc in sym.flags or lfNoDecl in sym.loc.flags:
              continue
            if n.kind == nkConstSection:
              let cval = constValNode(sym)
              if cval != nil and cval.kind in nkLiterals + {nkNilLit}:
                continue
              if not isGlob and cval != nil and cval.kind != nkEmpty:
                # Materialized lazily via emitConstAddr init-once global
                continue
              if isGlob:
                let gsym = cg.getOrEmitGlobal(sym)
                let ga = cg.w.fresh("%ga")
                cg.w.emitInst(ga & " = addr " & gsym)
                let l = cg.tc.getLayout(sym.typ)
                let srcN = if initN != nil and initN.kind != nkEmpty: initN else: cval
                cg.emitInitOnce(gsym, proc() =
                  if srcN != nil and srcN.kind != nkEmpty:
                    let iv = cg.emitExpr(srcN)
                    cg.emitCopyVal(ga, iv, l)
                  else:
                    cg.emitZeroSlot(ga, l)
                )
                cg.initializedGlobalConsts.incl(symKey(sym))
                continue
            cg.emitVarDecl(sym, initN, isGlob or sfGlobal in sym.flags)
          elif lhs.kind != nkEmpty and initN.kind != nkEmpty:
            # Lambda-lifted closure env field init: `var env.field = initExpr`
            let lv = cg.emitLValue(lhs)
            let rv = cg.emitExpr(initN)
            cg.emitCopyVal(lv.addrReg, rv, lv.layout, lv.align)
      elif def.kind == nkVarTuple:
        var hasProcGlobal = false
        var firstGlobalKey = ""
        if not isGlob:
          for i in 0..<(def.len - 2):
            if def[i].kind == nkSym and sfGlobal in def[i].sym.flags:
              hasProcGlobal = true
              firstGlobalKey = cg.getOrEmitGlobal(def[i].sym)
              break
        let doTupleBind = proc() =
          let tupV = cg.emitExpr(def[^1])
          let tl = tupV.layout
          for i in 0..<(def.len - 2):
            if i >= tl.fields.len: continue
            let f = tl.fields[i]
            let fp = cg.emitPtrOffset(tupV.reg, f.offset, "%vtf")
            let fv = cg.emitLoadVal(fp, f.typ, cg.tc.getLayout(f.typ), max(1, f.align))
            if def[i].kind == nkSym:
              let sym = def[i].sym
              let fl = cg.tc.getLayout(sym.typ)
              var slot = ""
              if isGlob or sfGlobal in sym.flags:
                let gsym = cg.getOrEmitGlobal(sym)
                slot = cg.w.fresh("%ga")
                cg.w.emitInst(slot & " = addr " & gsym)
              else:
                slot = cg.w.allocaBytes(max(1, fl.size), max(1, fl.align))
                cg.emitDbgLocalVar(sym, slot, fl)
                cg.locals[symKey(sym)] = LocalVar(slot: slot, typ: sym.typ, layout: fl)
              cg.emitCopyVal(slot, fv, fl)
            elif def[i].kind != nkEmpty:
              # Lambda-lifted closure env field target
              let lv = cg.emitLValue(def[i])
              cg.emitCopyVal(lv.addrReg, fv, lv.layout, lv.align)
        if hasProcGlobal:
          cg.emitInitOnce(firstGlobalKey & "_tup", doTupleBind)
        else:
          doTupleBind()

  of nkAsgn, nkFastAsgn, nkSinkAsgn:
    let lv = cg.emitLValue(n[0])
    let rv = cg.emitExpr(n[1])
    if n.kind == nkSinkAsgn and lv.layout.isAgg:
      cg.w.emitInst("memmove " & lv.addrReg & ", " & rv.reg & ", " & $max(1, lv.layout.size) & ", align " & $min(lv.align, max(1, rv.layout.align)))
    else:
      cg.emitCopyVal(lv.addrReg, rv, lv.layout, lv.align)

  of nkDiscardStmt:
    if n.len > 0 and n[0].kind != nkEmpty:
      discard cg.emitExpr(n[0])

  of nkWhileStmt:
    let lHdr = cg.w.fresh("whdr")
    let lBdy = cg.w.fresh("wbdy")
    let lEnd = cg.w.fresh("wend")
    cg.w.emitTerm("jmp " & lHdr)
    cg.w.emitLabel(lHdr)
    let cv = cg.emitExpr(n[0])
    let b1 = cg.toBoolI1(cv)
    cg.w.emitTerm("br " & b1 & ", " & lBdy & ", " & lEnd)
    cg.w.emitLabel(lBdy)
    cg.blocks.add(BlockTarget(sym: nil, breakLbl: lEnd, contLbl: lHdr, finallyDepth: cg.finallyStack.len))
    cg.emitStmt(n[1])
    discard cg.blocks.pop()
    cg.w.emitFallthrough(lHdr)
    cg.w.emitLabel(lEnd)

  of nkBreakStmt:
    let targetSym = if n.len > 0 and n[0].kind == nkSym: n[0].sym else: nil
    var foundIdx = -1
    for i in countdown(cg.blocks.high, 0):
      if targetSym == nil or cg.blocks[i].sym == targetSym:
        foundIdx = i
        break
    if foundIdx >= 0:
      let blk = cg.blocks[foundIdx]
      cg.runFinalliesDownTo(blk.finallyDepth)
      if not cg.w.isTerminated():
        cg.w.emitTerm("jmp " & blk.breakLbl)

  of nkContinueStmt:
    var foundIdx = -1
    for i in countdown(cg.blocks.high, 0):
      if cg.blocks[i].contLbl.len > 0:
        foundIdx = i
        break
    if foundIdx >= 0:
      let blk = cg.blocks[foundIdx]
      cg.runFinalliesDownTo(blk.finallyDepth)
      if not cg.w.isTerminated():
        cg.w.emitTerm("jmp " & blk.contLbl)

  of nkReturnStmt:
    if n.len > 0 and n[0].kind != nkEmpty:
      if n[0].kind in {nkAsgn, nkFastAsgn, nkSinkAsgn}:
        cg.emitStmt(n[0])
      else:
        let rv = cg.emitExpr(n[0])
        if cg.curResultSlot.len > 0:
          cg.emitCopyVal(cg.curResultSlot, rv, cg.curResultLayout)
    cg.emitReturnFromCurProc()

  of nkRaiseStmt:
    if n.len > 0 and n[0].kind != nkEmpty:
      let ev = cg.emitExpr(n[0])
      cg.w.emitInst("call @__nim_exc_raise(" & ev.reg & ")")
    else:
      cg.w.emitInst("call @__nim_exc_reraise()")
    cg.w.emitTerm("unreachable")

  of nkDefer:
    if cg.deferStack.len > 0:
      cg.deferStack[^1].add(n[0])

  of nkIfStmt, nkIfExpr, nkCaseStmt, nkBlockStmt, nkBlockExpr, nkTryStmt, nkHiddenTryStmt:
    discard cg.emitExpr(n)

  else:
    discard cg.emitExpr(n)

proc emitDeepCopyObjFields(cg: PirCodegen; dstPtr, srcPtr: string;
                           recNode: PNode; objL: PirTypeLayout) =
  if recNode == nil: return
  case recNode.kind
  of nkRecList:
    for c in recNode:
      cg.emitDeepCopyObjFields(dstPtr, srcPtr, c, objL)
  of nkSym:
    let fi = objL.findField(recNode.sym, recNode.sym.name.s)
    if fi >= 0:
      let f = objL.fields[fi]
      if cg.tc.needsDeepCopy(f.typ):
        let fl = cg.tc.getLayout(f.typ)
        let dfp = cg.emitPtrOffset(dstPtr, f.offset, "%dcf")
        let sfp = cg.emitPtrOffset(srcPtr, f.offset, "%scf")
        let fa = min(max(1, objL.align), max(1, f.align))
        cg.emitCopyVal(dfp, PirVal(reg: sfp, typ: f.typ, layout: fl), fl, fa)
  of nkRecCase:
    proc recNodeNeedsDeepCopy(n: PNode): bool =
      if n == nil: return false
      case n.kind
      of nkRecList:
        for c in n:
          if recNodeNeedsDeepCopy(c): return true
      of nkSym:
        return cg.tc.needsDeepCopy(n.sym.typ)
      of nkRecCase:
        for i in 1..<n.len:
          if n[i].len > 0 and recNodeNeedsDeepCopy(n[i][^1]): return true
      else: discard
      return false
    if not recNodeNeedsDeepCopy(recNode): return
    let discSym = if recNode[0].kind == nkSym: recNode[0].sym else: nil
    let dfi = if discSym != nil: objL.findField(discSym, discSym.name.s) else: -1
    if dfi < 0: return
    let df = objL.fields[dfi]
    let dPtr = cg.emitPtrOffset(srcPtr, df.offset, "%dcp")
    let dL = cg.tc.getLayout(df.typ)
    let dVal = cg.emitLoadVal(dPtr, df.typ, dL, min(max(1, objL.align), max(1, df.align)))
    let d64 = cg.toI64(dVal)
    let lEnd = cg.w.fresh("dcv_end")
    for i in 1..<recNode.len:
      let br = recNode[i]
      if br.kind == nkOfBranch:
        let lHit = cg.w.fresh("dcv_hit")
        let lNxt = cg.w.fresh("dcv_nxt")
        for j in 0..<(br.len - 1):
          let ch = br[j]
          let lTry = cg.w.fresh("dcv_try")
          if ch.kind == nkRange:
            let lo = cg.toI64(cg.emitExpr(ch[0]))
            let hi = cg.toI64(cg.emitExpr(ch[1]))
            let c1 = cg.w.fresh("%dcr1")
            let c2 = cg.w.fresh("%dcr2")
            let ok = cg.w.fresh("%dcro")
            let geOp = if dL.isSigned: "cmp_ge_s.i64 " else: "cmp_ge_u.i64 "
            let leOp = if dL.isSigned: "cmp_le_s.i64 " else: "cmp_le_u.i64 "
            cg.w.emitInst(c1 & " = " & geOp & d64 & ", " & lo)
            cg.w.emitInst(c2 & " = " & leOp & d64 & ", " & hi)
            cg.w.emitInst(ok & " = and.i8 " & c1 & ", " & c2)
            cg.w.emitTerm("br " & ok & ", " & lHit & ", " & lTry)
          else:
            let cv = cg.toI64(cg.emitExpr(ch))
            let ok = cg.w.fresh("%dco")
            cg.w.emitInst(ok & " = cmp_eq.i64 " & d64 & ", " & cv)
            cg.w.emitTerm("br " & ok & ", " & lHit & ", " & lTry)
          cg.w.emitLabel(lTry)
        cg.w.emitTerm("jmp " & lNxt)
        cg.w.emitLabel(lHit)
        cg.emitDeepCopyObjFields(dstPtr, srcPtr, br[^1], objL)
        cg.w.emitFallthrough(lEnd)
        cg.w.emitLabel(lNxt)
      elif br.kind == nkElse and br.len > 0:
        cg.emitDeepCopyObjFields(dstPtr, srcPtr, br[0], objL)
        cg.w.emitFallthrough(lEnd)
    cg.w.emitFallthrough(lEnd)
    cg.w.emitLabel(lEnd)
  else:
    discard

proc emitDeepCopyProc(cg: PirCodegen; symName: string; rawType: PType) =
  let t = skipNimType(rawType)
  let k = typeKey(t)
  if k in cg.emittedDeepCopy: return
  cg.emittedDeepCopy.incl(k)

  let l = cg.tc.getLayout(t)
  cg.curProc = nil
  cg.curRetLayout = PirTypeLayout(kind: ptkVoid, pirTy: "void", size: 0, align: 1)
  cg.curUsesSret = false
  cg.curResultSlot = ""
  cg.locals.clear()
  cg.blocks.setLen(0)
  cg.deferStack = @[@[]]
  cg.finallyStack.setLen(0)

  cg.w.beginFunc(".proc " & symName & " (%dst: ptr, %src: ptr) : void, cc \"c\"")
  let same = cg.w.fresh("%dcsame")
  let lRet = cg.w.fresh("dc_ret")
  let lGo = cg.w.fresh("dc_go")
  cg.w.emitInst(same & " = cmp_eq.ptr %dst, %src")
  cg.w.emitTerm("br " & same & ", " & lRet & ", " & lGo)
  cg.w.emitLabel(lRet)
  cg.w.emitTerm("ret")
  cg.w.emitLabel(lGo)

  case l.kind
  of ptkSeq:
    let el = cg.tc.getLayout(l.elemType)
    let esz = max(1, el.size)
    let ln = cg.w.fresh("%dcln")
    let isEmpty = cg.w.fresh("%dce")
    let lEmpty = cg.w.fresh("dc_emp")
    let lNonEmpty = cg.w.fresh("dc_ne")
    cg.w.emitInst(ln & " = load.i64 %src, align 8")
    cg.w.emitInst(isEmpty & " = cmp_le_s.i64 " & ln & ", 0")
    cg.w.emitTerm("br " & isEmpty & ", " & lEmpty & ", " & lNonEmpty)
    cg.w.emitLabel(lEmpty)
    cg.w.emitInst("call @__nim_seq_copy(%dst, %src, " & $esz & ")")
    cg.w.emitTerm("ret")
    cg.w.emitLabel(lNonEmpty)
    let tmpSeq = cg.w.allocaBytes(16, 8)
    cg.w.emitInst("call @__nim_seq_new(" & tmpSeq & ", " & ln & ", " & $esz & ")")
    let srcD = cg.w.fresh("%dcsd")
    let dstD = cg.w.fresh("%dcdd")
    cg.w.emitInst(srcD & " = call @__nim_seq_data(%src)")
    cg.w.emitInst(dstD & " = call @__nim_seq_data(" & tmpSeq & ")")
    cg.emitElemLoopCopy(dstD, srcD, ln, l.elemType, el)
    cg.w.emitInst("memmove %dst, " & tmpSeq & ", 16, align 8")
  of ptkArray:
    if l.arrayLen > 0 and l.elemType != nil:
      let el = cg.tc.getLayout(l.elemType)
      cg.emitElemLoopCopy("%dst", "%src", $l.arrayLen, l.elemType, el)
  of ptkTuple:
    cg.w.emitInst("memmove %dst, %src, " & $max(1, l.size) & ", align " & $max(1, l.align))
    for f in l.fields:
      if cg.tc.needsDeepCopy(f.typ):
        let fl = cg.tc.getLayout(f.typ)
        let dfp = cg.emitPtrOffset("%dst", f.offset, "%dcf")
        let sfp = cg.emitPtrOffset("%src", f.offset, "%scf")
        cg.emitCopyVal(dfp, PirVal(reg: sfp, typ: f.typ, layout: fl), fl, max(1, f.align))
  of ptkObject:
    cg.w.emitInst("memmove %dst, %src, " & $max(1, l.size) & ", align " & $max(1, l.align))
    proc walkBases(btRaw: PType) =
      let bt = skipNimType(btRaw)
      if bt == nil or bt.kind != tyObject: return
      if bt.len > 0 and bt.baseClass != nil:
        var bc = skipNimType(bt.baseClass)
        if bc != nil and bc.kind in {tyRef, tyPtr} and bc.len > 0:
          bc = skipNimType(bc.last)
        walkBases(bc)
      if bt.n != nil:
        cg.emitDeepCopyObjFields("%dst", "%src", bt.n, l)
    walkBases(t)
  else:
    cg.w.emitInst("memmove %dst, %src, " & $max(1, l.size) & ", align " & $max(1, l.align))

  cg.w.emitTerm("ret")
  cg.w.endFunc()

proc emitProc(cg: PirCodegen; entry: ProcEntry) =
  let sym = entry.sym
  let k = symKey(sym)
  if k in cg.emittedProcs: return
  cg.emittedProcs.incl(k)

  let fnTyp = skipNimType(sym.typ)
  let retT = if fnTyp != nil and fnTyp.kind == tyProc: fnTyp.returnType else: nil
  let retL = cg.tc.getLayout(retT)
  let isExportc = sfExportc in sym.flags
  let useSret = retL.isAgg
  let useCAbi = isCAbiProc(fnTyp, isImport = false)
  let useRetbuf = useSret and useCAbi
  let needThunk = cg.needsExportcCAbiThunk(sym)
  let isClosure = fnTyp != nil and fnTyp.kind == tyProc and fnTyp.callConv == ccClosure

  var paramDecls: seq[string] = @[]
  var paramDbgTys: seq[string] = @[]
  var thunkParamDecls: seq[string] = @[]
  var thunkFwdArgs: seq[string] = @[]
  if useSret:
    if useRetbuf:
      paramDecls.add("%sret: retbuf(" & cg.tc.getOrEmitPirType(retT) & ") noalias")
    else:
      paramDecls.add("%sret: ptr noalias")
    if needThunk:
      thunkParamDecls.add("%sret: retbuf(" & cg.tc.getOrEmitPirType(retT) & ") noalias")
      thunkFwdArgs.add("%sret")
    paramDbgTys.add("!t_ptr")

  let paramCount = if fnTyp != nil and fnTyp.kind == tyProc: fnTyp.len - 1 else: 0
  var paramSyms: seq[PSym] = @[]
  var paramRegs: seq[string] = @[]
  for i in 1..paramCount:
    let pt = fnTyp[i]
    let ps = if fnTyp.n != nil and i < fnTyp.n.len and fnTyp.n[i].kind == nkSym: fnTyp.n[i].sym else: nil
    let pl = cg.tc.getLayout(pt)
    let preg = "%p" & $i
    let isVar = pt != nil and pt.kind == tyVar
    let isByvalAgg = not isVar and pl.isAgg
    if isByvalAgg and useCAbi:
      paramDecls.add(preg & ": byval(" & cg.tc.getOrEmitPirType(pt) & ")")
      paramDbgTys.add("!t_ptr")
    else:
      let isPtrParam = isVar or pl.isAgg
      let pty = if isPtrParam: "ptr" elif pl.kind == ptkVoid: "i64" else: pl.pirTy
      let ext = if isPtrParam or pl.kind == ptkVoid: "" else: cabiExtAttr(pl)
      var pDecl = preg & ": " & pty
      if pty == "ptr" and ps != nil and sfNoalias in ps.flags:
        pDecl.add(" noalias")
      if ext.len > 0:
        pDecl.add(" " & ext)
      paramDecls.add(pDecl)
      paramDbgTys.add(if isPtrParam: "!t_ptr" elif pl.kind == ptkVoid: "!t_i64" else: dbgTypeForLayout(pl))
    if needThunk:
      if isByvalAgg:
        thunkParamDecls.add(preg & ": byval(" & cg.tc.getOrEmitPirType(pt) & ")")
      else:
        thunkParamDecls.add(paramDecls[^1])
      thunkFwdArgs.add(preg)
    paramSyms.add(ps)
    paramRegs.add(preg)

  # Closure environment parameter (also check transformed body's env param!)
  let procBody = transformBody(cg.graph, entry.idgen, sym, {})
  if cg.dumpAst:
    stderr.writeLine("=== PROC " & sym.name.s & " ===")
    stderr.writeLine(renderTree(procBody, {renderIds}))

  var envSym: PSym = nil
  if sym.ast != nil and paramsPos < sym.ast.len:
    # Check if lambdalifting added an env param to sym.typ.n
    if fnTyp != nil and fnTyp.n != nil and fnTyp.n.len > paramCount + 1:
      let lastN = fnTyp.n[^1]
      if lastN.kind == nkSym: envSym = lastN.sym
  if isClosure or envSym != nil:
    paramDecls.add("%env: ptr")
    paramDbgTys.add("!t_ptr")
    if needThunk:
      thunkFwdArgs.add("null")

  let retStr = if useSret or retL.kind == ptkVoid: "void" else: retL.pirTy
  let retExt = if useSret or retL.kind == ptkVoid: "" else: cabiExtAttr(retL)
  let retExtStr = if retExt.len > 0: ", " & retExt else: ""
  let retDbgTy = if useSret or retL.kind == ptkVoid: "void" else: dbgTypeForLayout(retL)
  let fnSymName = cg.symPirName(sym)
  let dbgProc = cg.emitDbgProc(sym.name.s, fnSymName, sym.info, retDbgTy, paramDbgTys)
  let dbgAttach = if dbgProc.spId.len > 0: ", !dbg " & dbgProc.spId else: ""
  let expStr = if isExportc and not needThunk: "export " else: ""
  let hdr = ".proc " & expStr & fnSymName & " (" & paramDecls.join(", ") & ") : " &
            retStr & ", cc \"c\"" & retExtStr & dbgAttach

  cg.curProc = sym
  cg.curIdgen = entry.idgen
  cg.curRetLayout = retL
  cg.curUsesSret = useSret
  cg.curResultSlot = ""
  cg.curResultLayout = retL
  cg.locals.clear()
  cg.blocks.setLen(0)
  cg.deferStack = @[@[]]
  cg.finallyStack.setLen(0)

  cg.w.beginFunc(hdr, dbgProc.spId, dbgProc.fid)

  # Bind result symbol (always zero-init + RTTI m_type init, including %sret for C callers!)
  if retL.kind != ptkVoid:
    if useSret:
      cg.curResultSlot = "%sret"
      cg.emitZeroSlot(cg.curResultSlot, retL)
    else:
      cg.curResultSlot = cg.w.allocaBytes(max(1, retL.size), max(1, retL.align))
      cg.emitZeroSlot(cg.curResultSlot, retL)
    if sym.ast != nil and resultPos < sym.ast.len and sym.ast[resultPos].kind == nkSym:
      let resSym = sym.ast[resultPos].sym
      cg.emitDbgLocalVar(resSym, cg.curResultSlot, retL)
      cg.locals[symKey(resSym)] = LocalVar(slot: cg.curResultSlot, typ: retT, layout: retL)

  # Bind parameters
  for i in 0..<paramSyms.len:
    let ps = paramSyms[i]
    if ps == nil: continue
    let pt = ps.typ
    let pl = cg.tc.getLayout(pt)
    if pl.kind == ptkVoid:
      continue
    let argNo = i + 1
    if pt.kind == tyVar:
      let innerT = if pt.len > 0: pt.elementType else: pt
      let innerL = cg.tc.getLayout(innerT)
      cg.emitDbgLocalVar(ps, paramRegs[i], innerL, argNo)
      cg.locals[symKey(ps)] = LocalVar(slot: paramRegs[i], typ: innerT, layout: innerL, isVarParam: true)
    elif pl.isAgg:
      cg.emitDbgLocalVar(ps, paramRegs[i], pl, argNo)
      cg.locals[symKey(ps)] = LocalVar(slot: paramRegs[i], typ: pt, layout: pl)
    else:
      let sl = cg.w.allocaBytes(max(1, pl.size), max(1, pl.align))
      cg.emitDbgLocalVar(ps, sl, pl, argNo)
      cg.w.emitInst("store." & pl.pirTy & " " & paramRegs[i] & ", " & sl & ", align " & $max(1, pl.align))
      cg.locals[symKey(ps)] = LocalVar(slot: sl, typ: pt, layout: pl)

  # Bind closure env param if lambdalifting created an extra env sym
  if isClosure and sym.ast != nil:
    # Lambdalifting stores the env param at sym.ast[paramsPos] or in the body as skParam named ":envP"
    proc findEnvParam(node: PNode): PSym =
      if node == nil: return nil
      if node.kind == nkSym and node.sym.kind == skParam and node.sym.name.s.startsWith(":envP"):
        return node.sym
      for c in node:
        let r = findEnvParam(c)
        if r != nil: return r
      return nil
    let es = if envSym != nil: envSym else: findEnvParam(procBody)
    if es != nil:
      let esl = cg.w.allocaBytes(cg.w.ptrBytes, cg.w.ptrBytes)
      cg.w.emitInst("store.ptr %env, " & esl & ", align " & $cg.w.ptrBytes)
      cg.locals[symKey(es)] = LocalVar(slot: esl, typ: es.typ, layout: cg.tc.getLayout(es.typ))

  cg.emitStmt(procBody)

  if not cg.w.isTerminated():
    cg.emitReturnFromCurProc()

  cg.w.endFunc()
  cg.curProc = nil

  # Emit exported C-ABI wrapper thunk for non-cdecl exportc procs with aggregates
  if needThunk:
    let cExportSym = pirSym(extCSymName(sym))
    let thunkHdr = ".proc export " & cExportSym & " (" & thunkParamDecls.join(", ") & ") : " &
                   retStr & ", cc \"c\"" & retExtStr
    cg.w.beginFunc(thunkHdr)
    if retStr == "void":
      cg.w.emitInst("call " & fnSymName & "(" & thunkFwdArgs.join(", ") & ")")
      cg.w.emitTerm("ret")
    else:
      let r = cg.w.fresh("%tr")
      cg.w.emitInst(r & " = call " & fnSymName & "(" & thunkFwdArgs.join(", ") & ")")
      cg.w.emitTerm("ret " & r)
    cg.w.endFunc()

proc emitModule*(cg: PirCodegen): string =
  cg.emitRuntimeExterns()

  # Generate method dispatchers from Nim's cgmeth BEFORE emitting module inits
  if cg.graph.methods.len > 0:
    generateIfMethodDispatchers(cg.graph, cg.graph.idgen)
  for disp in getDispatchers(cg.graph):
    cg.queueProc(disp)

  # Emit per-module init functions in dependency order (post-order from pirClose)
  var initFns: seq[string] = @[]
  var seenInit = initHashSet[int]()
  var orderedIdxs: seq[int] = @[]
  for idx in cg.modInitOrder:
    if idx notin seenInit:
      seenInit.incl(idx)
      orderedIdxs.add(idx)
  for idx in 0..<cg.modInits.len:
    if idx notin seenInit:
      orderedIdxs.add(idx)
  for idx in orderedIdxs:
    let mi = cg.modInits[idx]
    if mi.stmts.len == 0: continue
    let fnName = "@nim_init_" & sanitizeIdent(mi.module.name.s) & "_" & $mi.module.position
    initFns.add(fnName)
    cg.curProc = nil
    cg.curIdgen = mi.idgen
    cg.curRetLayout = PirTypeLayout(kind: ptkVoid, pirTy: "void", size: 0, align: 1)
    cg.curUsesSret = false
    cg.curResultSlot = ""
    cg.locals.clear()
    cg.blocks.setLen(0)
    cg.deferStack = @[@[]]
    let dbgInit = cg.emitDbgProc(mi.module.name.s & "_init", fnName, mi.module.info, "void", @[])
    let dbgAttach = if dbgInit.spId.len > 0: ", !dbg " & dbgInit.spId else: ""
    cg.w.beginFunc(".proc " & fnName & " () : void, cc \"c\"" & dbgAttach, dbgInit.spId, dbgInit.fid)
    for st in mi.stmts:
      cg.emitStmt(st)
    if not cg.w.isTerminated():
      cg.runDefers()
      cg.w.emitTerm("ret")
    cg.w.endFunc()

  # Drain reachable proc worklist and deep-copy helper worklist
  var qi = 0
  var dqi = 0
  while qi < cg.procQueue.len or dqi < cg.deepCopyQueue.len:
    while qi < cg.procQueue.len:
      let entry = cg.procQueue[qi]
      inc qi
      cg.emitProc(entry)
    while dqi < cg.deepCopyQueue.len:
      let dc = cg.deepCopyQueue[dqi]
      inc dqi
      cg.emitDeepCopyProc(dc.symName, dc.typ)

  # Emit C entry point `main(argc, argv) : i32`
  let dbgMain = cg.emitDbgProc("main", "@main", unknownLineInfo, "!t_i32", @["!t_i32", "!t_ptr"])
  let mainDbgAttach = if dbgMain.spId.len > 0: ", !dbg " & dbgMain.spId else: ""
  cg.w.beginFunc(".proc export @main (%argc: i32 signext, %argv: ptr) : i32, cc \"c\", signext" & mainDbgAttach,
                 dbgMain.spId, dbgMain.fid)
  cg.w.emitInst("call @__nim_init(%argc, %argv)")
  for ifn in initFns:
    cg.w.emitInst("call " & ifn & "()")
  cg.w.emitTerm("ret 0")
  cg.w.endFunc()

  result = cg.w.finish()

var gActiveCg: PirCodegen

proc pirOpen(graph: ModuleGraph; module: PSym; idgen: IdGenerator): PPassContext =
  let cg = gActiveCg
  if not cg.isSystemLikeModule(module):
    let idx = cg.modInits.len
    cg.modInits.add(ModInitEntry(module: module, idgen: idgen, stmts: @[]))
    cg.modInitIdx[module.position] = idx
  PirPassCtx(cg: cg, module: module, idgen: idgen)

proc pirProcess(c: PPassContext; n: PNode): PNode =
  let ctx = PirPassCtx(c)
  if not ctx.cg.isSystemLikeModule(ctx.module) and n != nil and n.kind != nkEmpty:
    let tn = transformStmt(ctx.cg.graph, ctx.idgen, ctx.module, n)
    if ctx.cg.dumpAst and sfMainModule in ctx.module.flags:
      stderr.writeLine("=== MODULE " & ctx.module.name.s & " ===")
      stderr.writeLine(renderTree(tn, {renderIds}))
    if ctx.module.position in ctx.cg.modInitIdx:
      ctx.cg.modInits[ctx.cg.modInitIdx[ctx.module.position]].stmts.add(tn)
  result = n

proc pirClose(graph: ModuleGraph; c: PPassContext; n: PNode): PNode =
  let ctx = PirPassCtx(c)
  if not ctx.cg.isSystemLikeModule(ctx.module):
    if n != nil and n.kind != nkEmpty:
      let tn = transformStmt(ctx.cg.graph, ctx.idgen, ctx.module, n)
      if ctx.module.position in ctx.cg.modInitIdx:
        ctx.cg.modInits[ctx.cg.modInitIdx[ctx.module.position]].stmts.add(tn)
    if ctx.module.position in ctx.cg.modInitIdx:
      ctx.cg.modInitOrder.add(ctx.cg.modInitIdx[ctx.module.position])
  result = n

proc makePirGenPass*(cg: PirCodegen): TPass =
  gActiveCg = cg
  result = makePass(pirOpen, pirProcess, pirClose)
