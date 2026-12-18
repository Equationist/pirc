# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

## CLI driver for nim-pir: Zero-upstream-edits Nim compiler frontend -> PIR v1.0.0 HIR.

import std/[os, osproc, strutils]
import compiler/[options, idents, modulegraphs, passes, lineinfos,
                 pathutils, condsyms, platform, nimconf, commands, extccomp]
import pir_writer, pir_codegen

proc printUsage() =
  stderr.writeLine("""Usage: nim-pir [options] <source.nim>
Options:
  --emit-pir          Emit PIR v1.0.0 HIR text (to stdout or -o <file>)
  --dump-ast          Dump transformed Nim AST to stderr
  --verify-hir        Verify emitted PIR with pirc --verify-hir
  --interp            Execute via pirc --interp (where supported)
  -S, --emit-asm      Emit target assembly via pirc
  -c                  Emit native object file (.o) via pirc
  -O0 | -O1 | -O2 | -O3  pirc optimization level (default: -O0)
  --target=<triple>   PIR target triple (default: pirc host triple)
  -p:<dir>, --path:<dir>   Add module search directory
  -d:<sym>, --define:<sym> Define compile-time symbol
  --nim-lib=<dir>     Override upstream Nim lib/ directory
  --pirc=<path>       Override pirc binary path (or set $PIRC)
  -g, --debug         Emit PIR debug info (.dbg_*, .file, .loc)
  -o, --output <path> Output file path
  -l<lib>             Extra link library
  -h, --help          Show this help""")

proc resolvePircPath(explicitPath, repoRoot: string): string =
  if explicitPath.len > 0:
    return explicitPath
  let envPirc = getEnv("PIRC", "")
  if envPirc.len > 0:
    return envPirc
  let cand = repoRoot / "build" / "pirc"
  if fileExists(cand):
    return cand
  let candSan = repoRoot / "build" / "pirc-san"
  if fileExists(candSan):
    return candSan
  result = "pirc"

proc queryPircTargetInfo(pircPath, reqTriple: string): PirTargetInfo =
  var cmd = quoteShell(pircPath)
  if reqTriple.len > 0:
    cmd.add(" --target=" & quoteShell(reqTriple))
  cmd.add(" --print-target-info")
  let (output, exitCode) = execCmdEx(cmd)
  if exitCode != 0:
    let msg = output.strip()
    if msg.len > 0:
      stderr.writeLine("nim-pir: " & msg)
    elif reqTriple.len > 0:
      stderr.writeLine("nim-pir: unsupported target '" & reqTriple & "'")
    else:
      stderr.writeLine("nim-pir: failed to query target info from " & pircPath)
    quit(1)

  result.ptrBytes = 8
  for rawLine in output.splitLines():
    let line = rawLine.strip()
    let eq = line.find('=')
    if eq <= 0: continue
    let k = line[0..<eq]
    let v = line[eq+1..^1]
    case k
    of "triple": result.triple = v
    of "arch": result.arch = v
    of "os": result.os = v
    of "abi": result.abi = v
    of "obj_format": result.objFormat = v
    of "pal": result.pal = v
    of "rt_pal": result.rtPal = v
    of "rt_arch": result.rtArch = v
    of "ptr_bytes":
      try: result.ptrBytes = parseInt(v)
      except ValueError: discard
    of "endian":
      result.bigEndian = (v == "big")
    else: discard

  if result.triple.len == 0 or result.arch.len == 0 or result.os.len == 0:
    stderr.writeLine("nim-pir: malformed --print-target-info output from " & pircPath)
    quit(1)

proc sanitizeTriple(triple: string): string =
  result = newStringOfCap(triple.len)
  for c in triple:
    if c in {'a'..'z', 'A'..'Z', '0'..'9', '_'}:
      result.add(c)
    else:
      result.add('_')

proc configureTarget(conf: ConfigRef; tinfo: PirTargetInfo) =
  let osKind = case tinfo.os
    of "macos": osMacosx
    of "linux": osLinux
    of "windows": osWindows
    of "freebsd": osFreebsd
    of "openbsd": osOpenbsd
    of "netbsd": osNetbsd
    of "dragonfly": osDragonfly
    else: osAny

  let cpuKind = case tinfo.arch
    of "x86_64": cpuAmd64
    of "i386": cpuI386
    of "aarch64": cpuArm64
    of "armv4t", "armv5te", "armv6", "armv7",
       "thumbv6m", "thumbv7m", "thumbv7em", "thumbv8m.base", "thumbv8m.main": cpuArm
    of "riscv64": cpuRiscV64
    of "riscv32", "riscv32ec": cpuRiscV32
    of "powerpc64": cpuPowerpc64
    of "powerpc64le": cpuPowerpc64el
    of "powerpc": cpuPowerpc
    of "mips64": cpuMips64
    of "mips64el": cpuMips64el
    of "mips": cpuMips
    of "mipsel": cpuMipsel
    of "sparc64": cpuSparc64
    of "sparc": cpuSparc
    of "s390x": cpuS390x
    of "m68k": cpuM68k
    of "loongarch64": cpuLoongArch64
    of "avr": cpuAVR
    of "msp430": cpuMSP430
    of "wasm32": cpuWasm32
    of "wasm64": cpuWasm64
    of "xtensa": cpuEsp
    else:
      if tinfo.ptrBytes == 2: cpuAVR
      elif tinfo.ptrBytes == 4:
        if tinfo.bigEndian: cpuPowerpc else: cpuI386
      else:
        if tinfo.bigEndian: cpuPowerpc64 else: cpuAmd64

  setTarget(conf.target, osKind, cpuKind)
  if osKind == osAny:
    # Bare-metal, UEFI, and Wasm targets have no hosted thread or OS virtual-memory
    # layer. Disable Nim threads (matching config/nim.cfg `@if any: threads:off`) and
    # select `useMalloc` so `system/mmdisp` uses `system/mm/malloc` instead of
    # `system/osalloc` (which rejects `osAny`).
    processSwitch("threads", "off", passCmd2, unknownLineInfo, conf)
    defineSymbol(conf.symbols, "useMalloc")

proc runCmd(cmd: string): int =
  execCmd(cmd)

proc ensureRtObj(cc, archFlag, extraCFlags, srcPath: string;
                 deps: openArray[string]; objPath, pidStr: string) =
  var needBuild = not fileExists(objPath) or fileNewer(srcPath, objPath)
  if not needBuild:
    for dep in deps:
      if dep.len > 0 and fileExists(dep) and fileNewer(dep, objPath):
        needBuild = true
        break
  if needBuild:
    let tmpObj = objPath & "." & pidStr & ".tmp"
    var cmd = quoteShell(cc) & " -std=c99 -O2"
    if extraCFlags.len > 0:
      cmd.add(" " & extraCFlags)
    if archFlag.len > 0:
      cmd.add(" " & archFlag)
    cmd.add(" -c " & quoteShell(srcPath) & " -o " & quoteShell(tmpObj))
    let rc = runCmd(cmd)
    if rc != 0:
      if fileExists(tmpObj): removeFile(tmpObj)
      quit(rc)
    moveFile(tmpObj, objPath)

proc main() =
  var
    emitPir = false
    dumpAst = false
    verifyHir = false
    interpMode = false
    emitAsm = false
    compileObj = false
    debugInfo = false
    optLevel = "-O0"
    reqTarget = ""
    nimLibOverride = getEnv("NIM_LIB_DIR", "")
    pircOverride = ""
    outPath = ""
    srcPath = ""
    searchPaths: seq[string] = @[]
    defines: seq[string] = @[]
    extraLibs: seq[string] = @[]

  var i = 1
  let argc = paramCount()
  while i <= argc:
    let a = paramStr(i)
    if a == "-h" or a == "--help":
      printUsage()
      quit(0)
    elif a == "--emit-pir": emitPir = true
    elif a == "--dump-ast": dumpAst = true
    elif a == "--verify-hir": verifyHir = true
    elif a == "--interp": interpMode = true
    elif a == "-S" or a == "--emit-asm": emitAsm = true
    elif a == "-c": compileObj = true
    elif a == "-g" or a == "--debug": debugInfo = true
    elif a in ["-O0", "-O1", "-O2", "-O3"]: optLevel = a
    elif a.startsWith("--target="): reqTarget = a[9..^1]
    elif a.startsWith("--nim-lib="): nimLibOverride = a[10..^1]
    elif a.startsWith("--pirc="): pircOverride = a[7..^1]
    elif a.startsWith("-p:"): searchPaths.add(a[3..^1])
    elif a.startsWith("--path:"): searchPaths.add(a[7..^1])
    elif a.startsWith("-p="): searchPaths.add(a[3..^1])
    elif a.startsWith("--path="): searchPaths.add(a[7..^1])
    elif a.startsWith("-d:"): defines.add(a[3..^1])
    elif a.startsWith("--define:"): defines.add(a[9..^1])
    elif a.startsWith("-d="): defines.add(a[3..^1])
    elif a.startsWith("--define="): defines.add(a[9..^1])
    elif a == "-o" or a == "--output":
      inc i
      if i <= argc: outPath = paramStr(i)
    elif a.startsWith("-o:"): outPath = a[3..^1]
    elif a.startsWith("-l"): extraLibs.add(a)
    elif a.startsWith("-"):
      stderr.writeLine("nim-pir: unknown option '" & a & "'")
      quit(1)
    else:
      srcPath = a
    inc i

  if srcPath.len == 0:
    printUsage()
    quit(1)

  let exeDir = parentDir(getAppFilename())
  let frontendDir = parentDir(exeDir)
  let repoRoot = parentDir(parentDir(frontendDir))
  let pircPath = resolvePircPath(pircOverride, repoRoot)
  let tinfo = queryPircTargetInfo(pircPath, reqTarget)
  let target = tinfo.triple

  var nimRoot = frontendDir / "build" / "upstream" / "nim"
  if nimLibOverride.len > 0:
    nimRoot = parentDir(nimLibOverride)
  let nimLib = if nimLibOverride.len > 0: nimLibOverride else: nimRoot / "lib"

  var conf = newConfigRef()
  conf.prefixDir = AbsoluteDir(nimRoot)
  conf.libpath = AbsoluteDir(nimLib)
  initDefines(conf.symbols)
  conf.setCmd cmdCompileToC
  conf.backend = backendC
  setFromProjectName(conf, absolutePath(srcPath))
  var cache = newIdentCache()
  var graph = newModuleGraph(cache, conf)
  configureTarget(conf, tinfo)
  processSwitch("hints", "off", passCmd2, unknownLineInfo, conf)
  processSwitch("warnings", "off", passCmd2, unknownLineInfo, conf)
  loadConfigs(DefaultConfig, cache, conf, graph.idgen)
  processSwitch("mm", "arc", passCmd2, unknownLineInfo, conf)
  processSwitch("hints", "off", passCmd2, unknownLineInfo, conf)
  processSwitch("warnings", "off", passCmd2, unknownLineInfo, conf)
  configureTarget(conf, tinfo)
  for sp in searchPaths:
    conf.searchPaths.add(AbsoluteDir(absolutePath(sp)))
  for d in defines:
    let eq = d.find('=')
    if eq >= 0:
      defineSymbol(conf.symbols, d[0..<eq], d[eq+1..^1])
    else:
      defineSymbol(conf.symbols, d)
  extccomp.initVars(conf)

  let optNum = if optLevel == "-O3": 3 elif optLevel == "-O2": 2 elif optLevel == "-O1": 1 else: 0
  let cg = newPirCodegen(graph, tinfo, debugInfo, dumpAst, optNum)
  registerPass(graph, semPass)
  registerPass(graph, makePirGenPass(cg))
  compileProject(graph)

  if conf.errorCounter > 0:
    quit(1)

  let pirText = cg.emitModule()

  if emitPir:
    if outPath.len > 0:
      writeFile(outPath, pirText)
    else:
      stdout.write(pirText)
    quit(0)

  let tmpDir = getTempDir()
  createDir(tmpDir)
  let baseName = splitFile(srcPath).name
  let pidStr = $getCurrentProcessId()
  let pirFile = tmpDir / ("nim_pir_" & baseName & "_" & pidStr & ".pir")
  writeFile(pirFile, pirText)

  if verifyHir:
    let rc = runCmd(quoteShell(pircPath) & " --verify-hir " & quoteShell(pirFile))
    removeFile(pirFile)
    quit(rc)

  if emitAsm:
    let asmOut = if outPath.len > 0: outPath else: baseName & ".s"
    let rc = runCmd(quoteShell(pircPath) & " --target=" & quoteShell(target) & " " &
                    optLevel & " -S " & quoteShell(pirFile) & " -o " & quoteShell(asmOut))
    removeFile(pirFile)
    quit(rc)

  if compileObj:
    let objOut = if outPath.len > 0: outPath else: baseName & ".o"
    let rc = runCmd(quoteShell(pircPath) & " --target=" & quoteShell(target) & " " &
                    optLevel & " -c " & quoteShell(pirFile) & " -o " & quoteShell(objOut))
    removeFile(pirFile)
    quit(rc)

  if interpMode:
    let rc = runCmd(quoteShell(pircPath) & " --interp " & optLevel & " " & quoteShell(pirFile))
    removeFile(pirFile)
    quit(rc)

  # Compile to native executable linked with nim_pir_rt.c + pir_rt.c + PAL (tinfo.rtPal)
  let objFile = tmpDir / ("nim_pir_" & baseName & "_" & pidStr & ".o")
  let rc1 = runCmd(quoteShell(pircPath) & " --target=" & quoteShell(target) & " " &
                   optLevel & " -c " & quoteShell(pirFile) & " -o " & quoteShell(objFile))
  removeFile(pirFile)
  if rc1 != 0: quit(rc1)

  let rtCacheDir = frontendDir / "build" / "rt_cache"
  createDir(rtCacheDir)

  let cc = getEnv("CC", "cc")
  let rtSrc = frontendDir / "runtime" / "nim_pir_rt.c"
  let commonRtHdr = parentDir(frontendDir) / "common" / "pir_rt_common.h"
  let pirRtSrc = repoRoot / "runtime" / "pir_rt.c"
  let pirOsHdr = repoRoot / "runtime" / "pir_os.h"
  let pirOsCommonInc = repoRoot / "runtime" / "pir_os_common.inc"
  let archFlag =
    if tinfo.os == "macos" and tinfo.arch == "x86_64": "-arch x86_64"
    elif tinfo.os == "macos" and tinfo.arch == "aarch64": "-arch arm64"
    else: ""
  let safeTriple = sanitizeTriple(tinfo.triple)
  let rtObj = rtCacheDir / ("nim_pir_rt_" & safeTriple & ".o")
  let pirRtObj = rtCacheDir / ("pir_rt_" & safeTriple & ".o")
  let pirRtCFlags = if tinfo.pal == "posix": "-D_XOPEN_SOURCE=700" else: ""

  ensureRtObj(cc, archFlag, "", rtSrc, [commonRtHdr, pirOsHdr], rtObj, pidStr)
  ensureRtObj(cc, archFlag, pirRtCFlags, pirRtSrc, [], pirRtObj, pidStr)

  var palObj = ""
  if tinfo.rtPal.len > 0:
    let palSrc = repoRoot / tinfo.rtPal
    palObj = rtCacheDir / ("pir_os_" & safeTriple & ".o")
    ensureRtObj(cc, archFlag, "", palSrc, [pirOsHdr, pirOsCommonInc], palObj, pidStr)

  var archRtObj = ""
  if tinfo.rtArch.len > 0 and tinfo.rtArch.endsWith(".c"):
    let archRtSrc = repoRoot / tinfo.rtArch
    if fileExists(archRtSrc):
      archRtObj = rtCacheDir / ("pir_rt_arch_" & safeTriple & ".o")
      ensureRtObj(cc, archFlag, "", archRtSrc, [], archRtObj, pidStr)

  let binOut = if outPath.len > 0: outPath else: baseName
  var linkCmd = quoteShell(cc)
  if archFlag.len > 0:
    linkCmd.add(" " & archFlag)
  linkCmd.add(" " & quoteShell(objFile) & " " & quoteShell(rtObj) & " " & quoteShell(pirRtObj))
  if palObj.len > 0:
    linkCmd.add(" " & quoteShell(palObj))
  if archRtObj.len > 0:
    linkCmd.add(" " & quoteShell(archRtObj))
  if tinfo.pal notin ["win32", "baremetal", "uefi"]:
    linkCmd.add(" -lm")
  if tinfo.pal == "posix":
    linkCmd.add(" -lpthread")
  for lib in extraLibs:
    linkCmd.add(" " & quoteShell(lib))
  linkCmd.add(" -o " & quoteShell(binOut))
  let rc2 = runCmd(linkCmd)
  removeFile(objFile)
  quit(rc2)

main()
