{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
program fpc_pir;

{$mode objfpc}
{$H+}

uses
  {$ifdef FPC_PIR_STAGE0}objpas,{$endif}
  SysUtils, compiler, fpc_pir_writer, fpc_pir_codegen;

function rt_system_exec(cmd: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_system';

procedure PrintHelp;
begin
  WriteLn('fpc-pir — FreePascal 3.2.4 -> PIR v1.0.0 HIR compiler bridge');
  WriteLn('');
  WriteLn('Usage: fpc-pir [options] <source.pas>');
  WriteLn('');
  WriteLn('Options:');
  WriteLn('  --emit-pir             Emit PIR v1.0.0 HIR text (to stdout or -o <file>)');
  WriteLn('  --dump-ast             Dump post-pass_1 FPC AST');
  WriteLn('  --verify-hir           Verify emitted PIR with pirc --verify-hir');
  WriteLn('  --interp               Execute emitted PIR via pirc --interp');
  WriteLn('  -S, --emit-asm         Emit target assembly via pirc');
  WriteLn('  -c                     Emit native object file (.o)');
  WriteLn('  -O0 | -O1 | -O2 | -O3  Optimization level for pirc (default: -O0)');
  WriteLn('  --target=<triple>      PIR target triple (default: aarch64-apple-darwin)');
  WriteLn('  -o, --output <path>    Output file path');
  WriteLn('  -Fu<dir>, --unit-path=<dir>  Add unit search directory');
  WriteLn('  -Fi<dir>               Add include search directory');
  WriteLn('  -FE<dir>, -FU<dir>     Set output executable / unit directory');
  WriteLn('  -d<sym>, --define <sym> Define conditional symbol');
  WriteLn('  -M<mode>               FPC dialect mode (objfpc, delphi, tp, fpc, iso)');
  WriteLn('  -l<lib>                Extra link library');
  WriteLn('  -g, --debug            Enable debug output');
  WriteLn('  --pirc=<path>          Override pirc binary path (or set $PIRC)');
  WriteLn('  --rtl-cache=<dir>      Override RTL PPU/object cache directory');
  WriteLn('  --per-unit-pir         Emit one .pir file per compiled unit');
  WriteLn('  --no-auto-rtl          Do not auto-build RTL cache');
  WriteLn('  -iV | -iTO | -iTP      Query upstream FPC version / target OS / target CPU');
  WriteLn('  -h, --help             Show this help');
end;

function ShellQuote(const S: AnsiString): AnsiString;
var
  I: SizeInt;
begin
  Result := '''';
  for I := 1 to Length(S) do
  begin
    if S[I] = '''' then Result := Result + '''\'''''
    else Result := Result + S[I];
  end;
  Result := Result + '''';
end;

function DirOf(const P: AnsiString): AnsiString;
var
  I: SizeInt;
begin
  for I := Length(P) downto 1 do
    if P[I] = '/' then Exit(Copy(P, 1, I - 1));
  Result := '.';
end;

function FindBridgeRoot(const ExePath: AnsiString): AnsiString;
var
  D, Cand: AnsiString;
begin
  D := DirOf(ExpandFileName(ExePath));
  { Case 1: <root>/bin/fpc-pir -> <root> }
  Cand := DirOf(D);
  if FileExists(Cand + '/runtime/fpc_pir_rt.c') then Exit(Cand);
  { Case 2: <root>/build/boot/fpc_pir_s1 -> <root> }
  Cand := DirOf(Cand);
  if FileExists(Cand + '/runtime/fpc_pir_rt.c') then Exit(Cand);
  { Fallback: CWD or frontends/fpc-pir }
  if FileExists('runtime/fpc_pir_rt.c') then Exit(GetCurrentDir);
  if FileExists('frontends/fpc-pir/runtime/fpc_pir_rt.c') then
    Exit(GetCurrentDir + '/frontends/fpc-pir');
  Result := Cand;
end;

function FindPirc(const BridgeRoot, Override: AnsiString): AnsiString;
var
  EnvVal, RepoRoot: AnsiString;
begin
  if Override <> '' then Exit(Override);
  EnvVal := GetEnvironmentVariable('PIRC');
  if (EnvVal <> '') and FileExists(EnvVal) then Exit(EnvVal);
  RepoRoot := DirOf(DirOf(BridgeRoot));
  if FileExists(RepoRoot + '/build/pirc') then Exit(RepoRoot + '/build/pirc');
  if FileExists('./build/pirc') then Exit('./build/pirc');
  Result := 'pirc';
end;

function ReadWholeFile(const Path: AnsiString): AnsiString;
var
  F: File;
  Sz: Int64;
begin
  Result := '';
  Assign(F, Path);
  Reset(F, 1);
  if IOResult <> 0 then Exit;
  Sz := FileSize(F);
  if Sz > 0 then
  begin
    SetLength(Result, Sz);
    BlockRead(F, PAnsiChar(Result)^, Sz);
  end;
  Close(F);
end;

function WriteWholeFile(const Path, Content: AnsiString): Boolean;
var
  F: File;
begin
  Result := False;
  Assign(F, Path);
  Rewrite(F, 1);
  if IOResult <> 0 then Exit;
  if Length(Content) > 0 then
    BlockWrite(F, PAnsiChar(Content)^, Length(Content));
  Close(F);
  Result := True;
end;

function StripTargetDirective(const PirText: AnsiString): AnsiString;
var
  I, N, LineStart: SizeInt;
  Line: AnsiString;
  OutBuf: TPirBuf;
begin
  N := Length(PirText);
  PirBufInit(OutBuf, N + 64);
  I := 1;
  while I <= N do
  begin
    LineStart := I;
    while (I <= N) and (PirText[I] <> #10) do I := I + 1;
    Line := Copy(PirText, LineStart, I - LineStart);
    if (I <= N) and (PirText[I] = #10) then I := I + 1;
    if Pos('.target ', Trim(Line)) <> 1 then
      PirBufPutLn(OutBuf, Line);
  end;
  Result := PirBufToStr(OutBuf);
  PirBufFree(OutBuf);
end;

var
  I, PC, RC, K: LongInt;
  Arg, NextArg: AnsiString;
  ModeEmitPir, ModeVerifyHir, ModeInterp, ModeEmitAsm, ModeCompileObj: Boolean;
  ModeDumpAst, ModeRawFpc, ModePerUnitPir, ModeNoAutoRtl, ModeBuildSystem: Boolean;
  OptLevel, TargetTriple, OutPath, PircPath, RtlCacheDir, OutUnitDir: AnsiString;
  SrcFile, FpcArgs, ExtraLibs, BridgeRoot, RepoRoot, RtlShimDir: AnsiString;
  TmpBase, TmpPir, TmpObj, InterpPir, RtObj, PirRtObj, Cmd, PirOut, InterpRtText: AnsiString;
  UnitPir, UnitObj, LinkObjs: AnsiString;
  FpcRes: LongInt;
  SkipNext: Boolean;
begin
  ModeEmitPir := False;
  ModeVerifyHir := False;
  ModeInterp := False;
  ModeEmitAsm := False;
  ModeCompileObj := False;
  ModeDumpAst := False;
  ModeRawFpc := False;
  ModePerUnitPir := False;
  ModeNoAutoRtl := False;
  ModeBuildSystem := False;
  OptLevel := '-O0';
  TargetTriple := 'aarch64-apple-darwin';
  OutPath := '';
  PircPath := '';
  RtlCacheDir := '';
  OutUnitDir := '';
  SrcFile := '';
  FpcArgs := '-n';
  ExtraLibs := '';

  PC := ParamCount;
  if PC = 0 then
  begin
    PrintHelp;
    Halt(0);
  end;

  I := 1;
  while I <= PC do
  begin
    Arg := ParamStr(I);
    SkipNext := False;
    if (Arg = '-h') or (Arg = '--help') then
    begin
      PrintHelp;
      Halt(0);
    end
    else if (Arg = '-iV') or (Arg = '-iTO') or (Arg = '-iTP') or (Arg = '-iSO') or (Arg = '-iSP') or (Arg = '-iW') then
    begin
      ModeRawFpc := True;
      FpcArgs := FpcArgs + ' ' + Arg;
    end
    else if Arg = '--raw-fpc' then
      ModeRawFpc := True
    else if Arg = '--emit-pir' then
      ModeEmitPir := True
    else if Arg = '--dump-ast' then
      ModeDumpAst := True
    else if Arg = '--verify-hir' then
      ModeVerifyHir := True
    else if Arg = '--interp' then
      ModeInterp := True
    else if (Arg = '-S') or (Arg = '--emit-asm') then
      ModeEmitAsm := True
    else if Arg = '-c' then
      ModeCompileObj := True
    else if Arg = '--per-unit-pir' then
      ModePerUnitPir := True
    else if Arg = '--no-auto-rtl' then
      ModeNoAutoRtl := True
    else if (Arg = '-O0') or (Arg = '-O1') or (Arg = '-O2') or (Arg = '-O3') then
      OptLevel := Arg
    else if (Arg = '-g') or (Arg = '--debug') then
      begin { accepted for CLI compatibility } end
    else if Pos('--target=', Arg) = 1 then
      TargetTriple := PirCanonicalTriple(Copy(Arg, 10, Length(Arg) - 9))
    else if Pos('--pirc=', Arg) = 1 then
      PircPath := Copy(Arg, 8, Length(Arg) - 7)
    else if Pos('--rtl-cache=', Arg) = 1 then
      RtlCacheDir := Copy(Arg, 13, Length(Arg) - 12)
    else if Pos('--unit-path=', Arg) = 1 then
      FpcArgs := FpcArgs + ' -Fu' + Copy(Arg, 13, Length(Arg) - 12)
    else if (Arg = '-o') or (Arg = '--output') then
    begin
      if I < PC then
      begin
        OutPath := ParamStr(I + 1);
        SkipNext := True;
      end;
    end
    else if (Arg = '-d') or (Arg = '--define') then
    begin
      if I < PC then
      begin
        NextArg := ParamStr(I + 1);
        FpcArgs := FpcArgs + ' -d' + NextArg;
        SkipNext := True;
      end;
    end
    else if (Length(Arg) > 2) and (Copy(Arg, 1, 2) = '-l') then
      ExtraLibs := ExtraLibs + ' ' + Arg
    else if Arg = '-Us' then
    begin
      ModeBuildSystem := True;
      ModeNoAutoRtl := True;
      FpcArgs := FpcArgs + ' -Us';
    end
    else if (Length(Arg) > 3) and (Copy(Arg, 1, 3) = '-FU') then
    begin
      OutUnitDir := Copy(Arg, 4, Length(Arg) - 3);
      FpcArgs := FpcArgs + ' ' + Arg;
    end
    else if (Length(Arg) > 0) and (Arg[1] = '-') then
    begin
      if Arg <> '-n' then
        FpcArgs := FpcArgs + ' ' + Arg;
    end
    else
      SrcFile := Arg;

    if SkipNext then I := I + 2 else I := I + 1;
  end;

  { Raw upstream FPC query/passthrough mode (-iV, -iTO, -iTP, etc.) }
  if ModeRawFpc and (not ModeEmitPir) and (not ModeVerifyHir) and (not ModeInterp) and
     (not ModePerUnitPir) and (not ModeEmitAsm) and (not ModeCompileObj) then
  begin
    PirCG.Enabled := False;
    Halt(compiler.Compile(''));
  end;

  if SrcFile = '' then
  begin
    WriteLn(StdErr, 'fpc-pir: error: no input source file specified');
    Halt(1);
  end;

  BridgeRoot := FindBridgeRoot(ParamStr(0));
  RepoRoot := DirOf(DirOf(BridgeRoot));
  PircPath := FindPirc(BridgeRoot, PircPath);
  RtlShimDir := BridgeRoot + '/runtime/fpc_rtl_shim';
  if RtlCacheDir = '' then
    RtlCacheDir := BridgeRoot + '/build/rtl_cache';

  { Ensure RTL PPU cache exists unless building system.pas or --no-auto-rtl }
  if (not ModeNoAutoRtl) and (not FileExists(RtlCacheDir + '/system.ppu')) then
  begin
    ForceDirectories(RtlCacheDir);
    Cmd := ShellQuote(ParamStr(0)) + ' --no-auto-rtl --per-unit-pir -Us'
         + ' -Fu' + ShellQuote(RtlShimDir)
         + ' -FE' + ShellQuote(RtlCacheDir)
         + ' -FU' + ShellQuote(RtlCacheDir)
         + ' ' + ShellQuote(RtlShimDir + '/system.pas');
    RC := rt_system_exec(PAnsiChar(Cmd));
    if RC <> 0 then
    begin
      WriteLn(StdErr, 'fpc-pir: error: failed to compile RTL system.pas');
      Halt(RC);
    end;
    { Compile core RTL shim units into cache }
    Cmd := 'for u in objpas strings math dos baseunix unix sysutils charset unixcp fpwidestring fpintres si_c; do '
         + ShellQuote(ParamStr(0)) + ' --no-auto-rtl --per-unit-pir'
         + ' -Fu' + ShellQuote(RtlCacheDir)
         + ' -Fu' + ShellQuote(RtlShimDir)
         + ' -FE' + ShellQuote(RtlCacheDir)
         + ' -FU' + ShellQuote(RtlCacheDir)
         + ' ' + ShellQuote(RtlShimDir) + '/"$u.pas" || exit 1; done';
    RC := rt_system_exec(PAnsiChar(Cmd));
    if RC <> 0 then
    begin
      WriteLn(StdErr, 'fpc-pir: error: failed to compile RTL shim units');
      Halt(RC);
    end;
  end;

  { Add RTL cache to unit search path unless building system.pas }
  if (not ModeBuildSystem) and DirectoryExists(RtlCacheDir) then
    FpcArgs := FpcArgs + ' -Fu' + RtlCacheDir;

  TmpBase := '/tmp/fpc_pir_' + IntToStr(Int64(GetProcessID));
  if OutUnitDir = '' then
  begin
    OutUnitDir := TmpBase + '_u';
    ForceDirectories(OutUnitDir);
    FpcArgs := FpcArgs + ' -FE' + OutUnitDir + ' -FU' + OutUnitDir;
  end
  else
    ForceDirectories(OutUnitDir);

  { Configure PIR codegen singleton }
  PirCG.TargetTriple := TargetTriple;
  PirCG.DumpAst := ModeDumpAst;
  PirCG.OutDir := OutUnitDir;
  PirCG.CombinedMode := not ModePerUnitPir;
  PirCG.Enabled := True;
  PirCG.ResetAll;

  FpcArgs := FpcArgs + ' ' + SrcFile;
  FpcRes := compiler.Compile(FpcArgs);
  if (FpcRes <> 0) or PirCG.HasError then
  begin
    if FpcRes = 0 then FpcRes := 1;
    Halt(FpcRes);
  end;

  { Per-unit PIR emission mode (e.g. RTL cache build or Stage-2 self-hosting) }
  if ModePerUnitPir then
    Halt(0);

  { --dump-ast alone without codegen outputs }
  if ModeDumpAst and (not ModeEmitPir) and (not ModeVerifyHir) and
     (not ModeInterp) and (not ModeEmitAsm) and (not ModeCompileObj) and (OutPath = '') then
    Halt(0);

  { --emit-pir }
  if ModeEmitPir then
  begin
    if OutPath <> '' then
    begin
      if not PirCG.WriteCombinedPir(OutPath) then
      begin
        WriteLn(StdErr, 'fpc-pir: error: cannot write ', OutPath);
        Halt(1);
      end;
    end
    else
      Write(PirCG.GetCombinedPir);
    Halt(0);
  end;

  { Write combined PIR to temp file for pirc }
  TmpPir := TmpBase + '.pir';
  if not PirCG.WriteCombinedPir(TmpPir) then
  begin
    WriteLn(StdErr, 'fpc-pir: error: cannot write temp PIR ', TmpPir);
    Halt(1);
  end;

  { --verify-hir }
  if ModeVerifyHir then
  begin
    Cmd := ShellQuote(PircPath) + ' --verify-hir ' + ShellQuote(TmpPir);
    RC := rt_system_exec(PAnsiChar(Cmd));
    DeleteFile(TmpPir);
    Halt(RC);
  end;

  { --interp }
  if ModeInterp then
  begin
    InterpRtText := ReadWholeFile(BridgeRoot + '/runtime/fpc_pir_rt_interp.pir');
    PirOut := ReadWholeFile(TmpPir);
    InterpPir := TmpBase + '_interp.pir';
    WriteWholeFile(InterpPir, '.target "' + TargetTriple + '"' + #10 + InterpRtText + #10 + StripTargetDirective(PirOut));
    Cmd := ShellQuote(PircPath) + ' --interp ' + OptLevel + ' ' + ShellQuote(InterpPir);
    RC := rt_system_exec(PAnsiChar(Cmd));
    DeleteFile(TmpPir);
    DeleteFile(InterpPir);
    Halt(RC);
  end;

  { -S / --emit-asm }
  if ModeEmitAsm then
  begin
    if OutPath = '' then OutPath := ChangeFileExt(SrcFile, '.s');
    Cmd := ShellQuote(PircPath) + ' --target=' + ShellQuote(TargetTriple) + ' ' + OptLevel + ' -S ' + ShellQuote(TmpPir) + ' -o ' + ShellQuote(OutPath);
    RC := rt_system_exec(PAnsiChar(Cmd));
    DeleteFile(TmpPir);
    Halt(RC);
  end;

  { -c (compile to native object file) }
  if ModeCompileObj then
  begin
    if OutPath = '' then OutPath := ChangeFileExt(SrcFile, '.o');
    Cmd := ShellQuote(PircPath) + ' --target=' + ShellQuote(TargetTriple) + ' ' + OptLevel + ' -c ' + ShellQuote(TmpPir) + ' -o ' + ShellQuote(OutPath);
    RC := rt_system_exec(PAnsiChar(Cmd));
    DeleteFile(TmpPir);
    Halt(RC);
  end;

  { Default: compile to native executable and link with fpc_pir_rt.o + pir_rt.o + RTL objs }
  if OutPath = '' then OutPath := ChangeFileExt(SrcFile, '');
  TmpObj := TmpBase + '.o';
  Cmd := ShellQuote(PircPath) + ' --target=' + ShellQuote(TargetTriple) + ' ' + OptLevel + ' -c ' + ShellQuote(TmpPir) + ' -o ' + ShellQuote(TmpObj);
  RC := rt_system_exec(PAnsiChar(Cmd));
  if RC <> 0 then
  begin
    DeleteFile(TmpPir);
    Halt(RC);
  end;

  { Ensure runtime object files exist in BridgeRoot/build/boot/ (shared with Makefile) }
  ForceDirectories(BridgeRoot + '/build/boot');
  RtObj := BridgeRoot + '/build/boot/fpc_pir_rt.o';
  PirRtObj := BridgeRoot + '/build/boot/pir_rt.o';
  Cmd := 'if [ ! -f ' + ShellQuote(RtObj) + ' ] || [ ' + ShellQuote(BridgeRoot + '/runtime/fpc_pir_rt.c') + ' -nt ' + ShellQuote(RtObj) + ' ]; then '
       + 'cc -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -c '
       + ShellQuote(BridgeRoot + '/runtime/fpc_pir_rt.c') + ' -o ' + ShellQuote(RtObj) + '; fi';
  if rt_system_exec(PAnsiChar(Cmd)) <> 0 then Halt(1);
  Cmd := 'if [ ! -f ' + ShellQuote(PirRtObj) + ' ] || [ ' + ShellQuote(RepoRoot + '/runtime/pir_rt.c') + ' -nt ' + ShellQuote(PirRtObj) + ' ]; then '
       + 'cc -std=c99 -O2 -c ' + ShellQuote(RepoRoot + '/runtime/pir_rt.c') + ' -o ' + ShellQuote(PirRtObj) + '; fi';
  if rt_system_exec(PAnsiChar(Cmd)) <> 0 then Halt(1);

  { Compile user unit .pir files in OutUnitDir -> .o if any exist }
  LinkObjs := ShellQuote(TmpObj);
  if DirectoryExists(OutUnitDir) then
  begin
    Cmd := 'for p in ' + ShellQuote(OutUnitDir) + '/*.pir; do '
         + '[ -f "$p" ] || continue; o="${p%.pir}.o"; '
         + 'if [ ! -f "$o" ] || [ "$p" -nt "$o" ]; then '
         + ShellQuote(PircPath) + ' --target=' + ShellQuote(TargetTriple) + ' ' + OptLevel + ' -c "$p" -o "$o" || exit 1; fi; done';
    if rt_system_exec(PAnsiChar(Cmd)) <> 0 then Halt(1);
    LinkObjs := LinkObjs + ' $(ls ' + ShellQuote(OutUnitDir) + '/*.o 2>/dev/null)';
  end;

  { Compile cached RTL .pir -> .o if present and needed }
  if DirectoryExists(RtlCacheDir) then
  begin
    Cmd := 'for p in ' + ShellQuote(RtlCacheDir) + '/*.pir; do '
         + '[ -f "$p" ] || continue; o="${p%.pir}.o"; '
         + 'if [ ! -f "$o" ] || [ "$p" -nt "$o" ]; then '
         + ShellQuote(PircPath) + ' --target=' + ShellQuote(TargetTriple) + ' -O1 -c "$p" -o "$o" || exit 1; fi; done';
    if rt_system_exec(PAnsiChar(Cmd)) <> 0 then Halt(1);
    LinkObjs := LinkObjs + ' ' + ShellQuote(RtlCacheDir) + '/*.o';
  end;

  { Link final executable }
  Cmd := 'cc ' + LinkObjs + ' ' + ShellQuote(RtObj) + ' ' + ShellQuote(PirRtObj) + ExtraLibs + ' -lm -o ' + ShellQuote(OutPath);
  RC := rt_system_exec(PAnsiChar(Cmd));
  DeleteFile(TmpPir);
  DeleteFile(TmpObj);
  Halt(RC);
end.
