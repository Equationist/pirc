# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT

## CLI driver for nim-pir: Zero-upstream-edits Nim compiler frontend -> PIR v1.0.0 HIR.

import std/[os, osproc, strutils]
import compiler/[options, idents, ast, modulegraphs, passes, sem, lineinfos,
                 pathutils, condsyms, msgs, platform, nimconf, commands, extccomp]
import pir_codegen

proc defaultHostTriple(): string =
  when defined(macosx) and defined(arm64):
    "aarch64-apple-darwin"
  elif defined(macosx) and defined(amd64):
    "x86_64-apple-darwin"
  elif defined(linux) and defined(arm64):
    "aarch64-unknown-linux-gnu"
  elif defined(linux) and defined(amd64):
    "x86_64-unknown-linux-gnu"
  else:
    "x86_64-unknown-linux-gnu"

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
  --target=<triple>   PIR target triple (default: """ & defaultHostTriple() & """)
  -p:<dir>, --path:<dir>   Add module search directory
  -d:<sym>, --define:<sym> Define compile-time symbol
  --nim-lib=<dir>     Override upstream Nim lib/ directory
  --pirc=<path>       Override pirc binary path (or set $PIRC)
  -g, --debug         Emit PIR debug info (.dbg_*, .file, .loc)
  -o, --output <path> Output file path
  -l<lib>             Extra link library
  -h, --help          Show this help""")

proc configureTarget(conf: ConfigRef; triple: string) =
  let t = triple.toLowerAscii()
  var osKind = osMacosx
  if "linux" in t: osKind = osLinux
  elif "freebsd" in t: osKind = osFreebsd
  elif "openbsd" in t: osKind = osOpenbsd
  elif "windows" in t or "msvc" in t or "mingw" in t: osKind = osWindows

  var cpuKind = cpuArm64
  if t.startsWith("x86_64") or t.startsWith("amd64"): cpuKind = cpuAmd64
  elif t.startsWith("i386") or t.startsWith("i686"): cpuKind = cpuI386
  elif t.startsWith("riscv64"): cpuKind = cpuRiscv64
  elif t.startsWith("riscv32"): cpuKind = cpuRiscv32
  elif t.startsWith("arm-") or t.startsWith("armv") or t.startsWith("thumb"): cpuKind = cpuArm
  elif t.startsWith("powerpc64"): cpuKind = cpuPowerpc64el
  elif t.startsWith("powerpc-"): cpuKind = cpuPowerpc
  elif t.startsWith("mips64"): cpuKind = cpuMips64
  elif t.startsWith("mips"): cpuKind = cpuMips
  elif t.startsWith("sparc"): cpuKind = cpuSparc
  elif t.startsWith("avr"): cpuKind = cpuAvr
  elif t.startsWith("msp430"): cpuKind = cpuMsp430
  setTarget(conf.target, osKind, cpuKind)

proc runCmd(cmd: string): int =
  execCmd(cmd)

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
    target = defaultHostTriple()
    nimLibOverride = getEnv("NIM_LIB_DIR", "")
    pircPath = getEnv("PIRC", "")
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
    elif a.startsWith("--target="): target = a[9..^1]
    elif a.startsWith("--nim-lib="): nimLibOverride = a[10..^1]
    elif a.startsWith("--pirc="): pircPath = a[7..^1]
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
  if pircPath.len == 0:
    pircPath = repoRoot / "build" / "pirc"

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
  processSwitch("hints", "off", passCmd2, unknownLineInfo, conf)
  processSwitch("warnings", "off", passCmd2, unknownLineInfo, conf)
  loadConfigs(DefaultConfig, cache, conf, graph.idgen)
  processSwitch("mm", "arc", passCmd2, unknownLineInfo, conf)
  processSwitch("hints", "off", passCmd2, unknownLineInfo, conf)
  processSwitch("warnings", "off", passCmd2, unknownLineInfo, conf)
  configureTarget(conf, target)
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
  let cg = newPirCodegen(graph, target, debugInfo, dumpAst, optNum)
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

  let tmpDir = frontendDir / "build" / "rt_cache"
  createDir(tmpDir)
  let baseName = splitFile(srcPath).name
  let pirFile = tmpDir / (baseName & "_" & $getCurrentProcessId() & ".pir")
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

  # Compile to native executable linked with nim_pir_rt.c + pir_rt.c
  let objFile = tmpDir / (baseName & "_" & $getCurrentProcessId() & ".o")
  let rc1 = runCmd(quoteShell(pircPath) & " --target=" & quoteShell(target) & " " &
                   optLevel & " -c " & quoteShell(pirFile) & " -o " & quoteShell(objFile))
  removeFile(pirFile)
  if rc1 != 0: quit(rc1)

  let cc = getEnv("CC", "cc")
  let rtSrc = frontendDir / "runtime" / "nim_pir_rt.c"
  let pirRtSrc = repoRoot / "runtime" / "pir_rt.c"
  let archFlag = if target.startsWith("x86_64-apple-darwin"): "-arch x86_64"
                 elif target.startsWith("aarch64-apple-darwin"): "-arch arm64"
                 else: ""
  let tag = if archFlag.len > 0: target.replace("-", "_") else: "host"
  let rtObj = tmpDir / ("nim_pir_rt_" & tag & ".o")
  let pirRtObj = tmpDir / ("pir_rt_" & tag & ".o")
  let pidStr = $getCurrentProcessId()

  if not fileExists(rtObj) or fileNewer(rtSrc, rtObj):
    let rtTmp = rtObj & "." & pidStr & ".tmp"
    let rcRt = runCmd(quoteShell(cc) & " -std=c99 -D_XOPEN_SOURCE=700 -O2 " & archFlag &
                      " -c " & quoteShell(rtSrc) & " -o " & quoteShell(rtTmp))
    if rcRt != 0:
      if fileExists(rtTmp): removeFile(rtTmp)
      quit(rcRt)
    moveFile(rtTmp, rtObj)
  if not fileExists(pirRtObj) or fileNewer(pirRtSrc, pirRtObj):
    let pirRtTmp = pirRtObj & "." & pidStr & ".tmp"
    let rcPrt = runCmd(quoteShell(cc) & " -std=c99 -D_XOPEN_SOURCE=700 -O2 " & archFlag &
                       " -c " & quoteShell(pirRtSrc) & " -o " & quoteShell(pirRtTmp))
    if rcPrt != 0:
      if fileExists(pirRtTmp): removeFile(pirRtTmp)
      quit(rcPrt)
    moveFile(pirRtTmp, pirRtObj)

  let binOut = if outPath.len > 0: outPath else: baseName
  var linkCmd = quoteShell(cc) & " " & archFlag & " " & quoteShell(objFile) & " " &
                quoteShell(rtObj) & " " & quoteShell(pirRtObj) & " -lm"
  for lib in extraLibs:
    linkCmd.add(" " & quoteShell(lib))
  linkCmd.add(" -o " & quoteShell(binOut))
  let rc2 = runCmd(linkCmd)
  removeFile(objFile)
  quit(rc2)

main()
