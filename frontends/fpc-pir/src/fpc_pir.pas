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

type
  TPirTargetInfo = record
    Triple: AnsiString;
    Arch: AnsiString;
    OS: AnsiString;
    Pal: AnsiString;
    RtPal: AnsiString;
    PtrBytes: LongInt;
    Endian: AnsiString;
  end;

function rt_system_exec(cmd: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_system';
function rt_run_process(exe: PAnsiChar; argv: Pointer; argc: LongInt; var out_ansi: AnsiString): LongInt; cdecl; external 'c' name 'fpc_pir_run_process';
function rt_mkdtemp(prefix: PAnsiChar): AnsiString; cdecl; external 'c' name 'fpc_pir_mkdtemp';
procedure rt_rmdir_rf(path: PAnsiChar); cdecl; external 'c' name 'fpc_pir_rmdir_rf';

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
  WriteLn('  --target=<triple>      PIR target triple (default: host target via pirc)');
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

function QueryTargetInfo(const PircPath, ReqTriple: AnsiString; var Info: TPirTargetInfo): Boolean;
var
  Argv: array[0..1] of PAnsiChar;
  Arg0, Arg1, OutText, Line, K, V: AnsiString;
  Argc, RC: LongInt;
  I, N, LineStart, EqPos: SizeInt;
begin
  Result := False;
  Info.Triple := '';
  Info.Arch := '';
  Info.OS := '';
  Info.Pal := '';
  Info.RtPal := '';
  Info.PtrBytes := 8;
  Info.Endian := 'little';

  Arg1 := '--print-target-info';
  if ReqTriple <> '' then
  begin
    Arg0 := '--target=' + ReqTriple;
    Argv[0] := PAnsiChar(Arg0);
    Argv[1] := PAnsiChar(Arg1);
    Argc := 2;
  end
  else
  begin
    Argv[0] := PAnsiChar(Arg1);
    Argv[1] := nil;
    Argc := 1;
  end;

  OutText := '';
  RC := rt_run_process(PAnsiChar(PircPath), @Argv[0], Argc, OutText);
  if RC <> 0 then Exit(False);

  N := Length(OutText);
  I := 1;
  while I <= N do
  begin
    LineStart := I;
    while (I <= N) and (OutText[I] <> #10) do I := I + 1;
    Line := Trim(Copy(OutText, LineStart, I - LineStart));
    if (I <= N) and (OutText[I] = #10) then I := I + 1;
    EqPos := Pos('=', Line);
    if EqPos > 1 then
    begin
      K := Copy(Line, 1, EqPos - 1);
      V := Copy(Line, EqPos + 1, Length(Line) - EqPos);
      if K = 'triple' then Info.Triple := V
      else if K = 'arch' then Info.Arch := V
      else if K = 'os' then Info.OS := V
      else if K = 'pal' then Info.Pal := V
      else if K = 'rt_pal' then Info.RtPal := V
      else if K = 'ptr_bytes' then Info.PtrBytes := StrToIntDef(V, 8)
      else if K = 'endian' then Info.Endian := V;
    end;
  end;
  Result := Info.Triple <> '';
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

function ExtractPirSymFromLine(const TrimmedLine: AnsiString; var Sym: AnsiString): Boolean;
var
  AtPos, J, N: SizeInt;
begin
  Sym := '';
  AtPos := Pos('@', TrimmedLine);
  if AtPos <= 0 then Exit(False);
  N := Length(TrimmedLine);
  if (AtPos < N) and (TrimmedLine[AtPos + 1] = '"') then
  begin
    J := AtPos + 2;
    while (J <= N) and (TrimmedLine[J] <> '"') do
    begin
      if (TrimmedLine[J] = '\') and (J < N) then J := J + 2
      else J := J + 1;
    end;
    if J <= N then Sym := Copy(TrimmedLine, AtPos, J - AtPos + 1)
    else Sym := Copy(TrimmedLine, AtPos, N - AtPos + 1);
    Exit(True);
  end;
  J := AtPos + 1;
  while (J <= N) and (TrimmedLine[J] <> ' ') and (TrimmedLine[J] <> #9) and
        (TrimmedLine[J] <> '(') and (TrimmedLine[J] <> ',') and (TrimmedLine[J] <> ':') do
    J := J + 1;
  Sym := Copy(TrimmedLine, AtPos, J - AtPos);
  Result := Length(Sym) > 1;
end;

function MergeInterpPir(const TargetTriple, InterpRtText, UserPirText: AnsiString): AnsiString;
var
  I, N, LineStart: SizeInt;
  Line, Trimmed, Sym: AnsiString;
  OutBuf: TPirBuf;
  Seen: TPirHashMap;
  IsExternDecl: Boolean;
begin
  HashMapInit(Seen, 256);
  { Collect all symbols declared or defined in the interpreter runtime }
  N := Length(InterpRtText);
  I := 1;
  while I <= N do
  begin
    LineStart := I;
    while (I <= N) and (InterpRtText[I] <> #10) do I := I + 1;
    Trimmed := Trim(Copy(InterpRtText, LineStart, I - LineStart));
    if (I <= N) and (InterpRtText[I] = #10) then I := I + 1;
    if (Pos('.proc ', Trimmed) = 1) or (Pos('.data ', Trimmed) = 1) or
       (Pos('.rodata ', Trimmed) = 1) or (Pos('.alias ', Trimmed) = 1) then
    begin
      if ExtractPirSymFromLine(Trimmed, Sym) then
        HashMapPut(Seen, Sym, '1');
    end;
  end;

  PirBufInit(OutBuf, Length(InterpRtText) + Length(UserPirText) + 128);
  PirBufPutLn(OutBuf, '.target "' + TargetTriple + '"');
  PirBufPutStr(OutBuf, InterpRtText);
  PirBufPutLn(OutBuf, '');

  { Append user PIR, stripping .target and deduplicating extern declarations }
  N := Length(UserPirText);
  I := 1;
  while I <= N do
  begin
    LineStart := I;
    while (I <= N) and (UserPirText[I] <> #10) do I := I + 1;
    Line := Copy(UserPirText, LineStart, I - LineStart);
    if (I <= N) and (UserPirText[I] = #10) then I := I + 1;
    Trimmed := Trim(Line);
    if Pos('.target ', Trimmed) = 1 then Continue;
    IsExternDecl := (Pos('.proc extern ', Trimmed) = 1) or
                    (Pos('.data extern ', Trimmed) = 1) or
                    (Pos('.rodata extern ', Trimmed) = 1);
    if IsExternDecl and ExtractPirSymFromLine(Trimmed, Sym) then
    begin
      if HashMapHas(Seen, Sym) then Continue;
      HashMapPut(Seen, Sym, '1');
    end;
    PirBufPutLn(OutBuf, Line);
  end;

  Result := PirBufToStr(OutBuf);
  PirBufFree(OutBuf);
end;

function EnsureCObjUpToDate(const CcBin, ArchFlags, CFlags, SrcPath, ObjPath: AnsiString): Boolean;
var
  Cmd: AnsiString;
begin
  if FileExists(ObjPath) and (FileAge(ObjPath) >= FileAge(SrcPath)) then
    Exit(True);
  Cmd := ShellQuote(CcBin) + ArchFlags + ' ' + CFlags + ' -c ' + ShellQuote(SrcPath) + ' -o ' + ShellQuote(ObjPath);
  Result := rt_system_exec(PAnsiChar(Cmd)) = 0;
end;

function CompileAndCollectUnitObjs(const Dir, PircPath, TargetTriple, OptLevel: AnsiString;
                                   var LinkObjs: AnsiString): Boolean;
var
  SR: TSearchRec;
  PirFile, ObjFile, Cmd: AnsiString;
begin
  Result := True;
  if not DirectoryExists(Dir) then Exit(True);
  { First compile any .pir files in Dir whose .o is missing or stale }
  if FindFirst(Dir + '/*.pir', faAnyFile, SR) = 0 then
  begin
    repeat
      if (SR.Attr and faDirectory) = 0 then
      begin
        PirFile := Dir + '/' + SR.Name;
        ObjFile := ChangeFileExt(PirFile, '.o');
        if (not FileExists(ObjFile)) or (FileAge(ObjFile) < FileAge(PirFile)) then
        begin
          Cmd := ShellQuote(PircPath) + ' --target=' + ShellQuote(TargetTriple) + ' ' + OptLevel
               + ' -c ' + ShellQuote(PirFile) + ' -o ' + ShellQuote(ObjFile);
          if rt_system_exec(PAnsiChar(Cmd)) <> 0 then
          begin
            FindClose(SR);
            Exit(False);
          end;
        end;
      end;
    until FindNext(SR) <> 0;
    FindClose(SR);
  end;
  { Collect all .o files in Dir with safe quoting }
  if FindFirst(Dir + '/*.o', faAnyFile, SR) = 0 then
  begin
    repeat
      if (SR.Attr and faDirectory) = 0 then
        LinkObjs := LinkObjs + ' ' + ShellQuote(Dir + '/' + SR.Name);
    until FindNext(SR) <> 0;
    FindClose(SR);
  end;
end;

var
  I, PC, RC: LongInt;
  Arg, NextArg: AnsiString;
  ModeEmitPir, ModeVerifyHir, ModeInterp, ModeEmitAsm, ModeCompileObj: Boolean;
  ModeDumpAst, ModeRawFpc, ModePerUnitPir, ModeNoAutoRtl, ModeBuildSystem: Boolean;
  OptLevel, ReqTriple, TargetTriple, OutPath, PircPath, RtlCacheDir, OutUnitDir: AnsiString;
  SrcFile, FpcArgs, ExtraLibs, BridgeRoot, RepoRoot, RtlShimDir: AnsiString;
  TmpDir, TmpPir, TmpObj, InterpPir, RtObj, PirRtObj, PirOsObj, PirOsSrc: AnsiString;
  CcBin, ArchFlags, SafeTriple, PalLibs, Cmd, PirOut, InterpRtText, LinkObjs: AnsiString;
  TInfo: TPirTargetInfo;
  FpcRes: LongInt;
  SkipNext: Boolean;
  RtlUnits: array[0..11] of AnsiString;
  UI: LongInt;

  procedure CleanupAndHalt(Code: LongInt);
  begin
    if TmpDir <> '' then
      rt_rmdir_rf(PAnsiChar(TmpDir));
    Halt(Code);
  end;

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
  ReqTriple := '';
  TargetTriple := '';
  OutPath := '';
  PircPath := '';
  RtlCacheDir := '';
  OutUnitDir := '';
  SrcFile := '';
  FpcArgs := '-n';
  ExtraLibs := '';
  TmpDir := '';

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
      ReqTriple := PirCanonicalTriple(Copy(Arg, 10, Length(Arg) - 9))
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
      ExtraLibs := ExtraLibs + ' ' + ShellQuote(Arg)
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

  { Resolve canonical target metadata via pirc --print-target-info }
  if not QueryTargetInfo(PircPath, ReqTriple, TInfo) then
  begin
    WriteLn(StdErr, 'fpc-pir: error: failed to query target info from ', PircPath);
    Halt(1);
  end;
  TargetTriple := TInfo.Triple;

  { Ensure RTL PPU cache exists unless building system.pas or --no-auto-rtl }
  if (not ModeNoAutoRtl) and (not FileExists(RtlCacheDir + '/system.ppu')) then
  begin
    ForceDirectories(RtlCacheDir);
    Cmd := ShellQuote(ParamStr(0)) + ' --no-auto-rtl --per-unit-pir'
         + ' --pirc=' + ShellQuote(PircPath)
         + ' --target=' + ShellQuote(TargetTriple)
         + ' -Us'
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
    RtlUnits[0] := 'objpas';
    RtlUnits[1] := 'strings';
    RtlUnits[2] := 'math';
    RtlUnits[3] := 'dos';
    RtlUnits[4] := 'baseunix';
    RtlUnits[5] := 'unix';
    RtlUnits[6] := 'sysutils';
    RtlUnits[7] := 'charset';
    RtlUnits[8] := 'unixcp';
    RtlUnits[9] := 'fpwidestring';
    RtlUnits[10] := 'fpintres';
    RtlUnits[11] := 'si_c';
    for UI := 0 to 11 do
    begin
      Cmd := ShellQuote(ParamStr(0)) + ' --no-auto-rtl --per-unit-pir'
           + ' --pirc=' + ShellQuote(PircPath)
           + ' --target=' + ShellQuote(TargetTriple)
           + ' -Fu' + ShellQuote(RtlCacheDir)
           + ' -Fu' + ShellQuote(RtlShimDir)
           + ' -FE' + ShellQuote(RtlCacheDir)
           + ' -FU' + ShellQuote(RtlCacheDir)
           + ' ' + ShellQuote(RtlShimDir + '/' + RtlUnits[UI] + '.pas');
      RC := rt_system_exec(PAnsiChar(Cmd));
      if RC <> 0 then
      begin
        WriteLn(StdErr, 'fpc-pir: error: failed to compile RTL shim unit ', RtlUnits[UI]);
        Halt(RC);
      end;
    end;
  end;

  { Add RTL cache to unit search path unless building system.pas }
  if (not ModeBuildSystem) and DirectoryExists(RtlCacheDir) then
    FpcArgs := FpcArgs + ' -Fu' + RtlCacheDir;

  { Create private PAL temp directory (cleaned up before exit) }
  TmpDir := rt_mkdtemp('fpc_pir_');
  if TmpDir = '' then
  begin
    WriteLn(StdErr, 'fpc-pir: error: cannot create temporary directory');
    Halt(1);
  end;

  if OutUnitDir = '' then
  begin
    OutUnitDir := TmpDir + '/u';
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
    CleanupAndHalt(FpcRes);
  end;

  { Per-unit PIR emission mode (e.g. RTL cache build or Stage-2 self-hosting) }
  if ModePerUnitPir then
    CleanupAndHalt(0);

  { --dump-ast alone without codegen outputs }
  if ModeDumpAst and (not ModeEmitPir) and (not ModeVerifyHir) and
     (not ModeInterp) and (not ModeEmitAsm) and (not ModeCompileObj) and (OutPath = '') then
    CleanupAndHalt(0);

  { --emit-pir }
  if ModeEmitPir then
  begin
    if OutPath <> '' then
    begin
      if not PirCG.WriteCombinedPir(OutPath) then
      begin
        WriteLn(StdErr, 'fpc-pir: error: cannot write ', OutPath);
        CleanupAndHalt(1);
      end;
    end
    else
      Write(PirCG.GetCombinedPir);
    CleanupAndHalt(0);
  end;

  { Write combined PIR to temp file for pirc }
  TmpPir := TmpDir + '/out.pir';
  if not PirCG.WriteCombinedPir(TmpPir) then
  begin
    WriteLn(StdErr, 'fpc-pir: error: cannot write temp PIR ', TmpPir);
    CleanupAndHalt(1);
  end;

  { --verify-hir }
  if ModeVerifyHir then
  begin
    Cmd := ShellQuote(PircPath) + ' --verify-hir ' + ShellQuote(TmpPir);
    RC := rt_system_exec(PAnsiChar(Cmd));
    CleanupAndHalt(RC);
  end;

  { --interp }
  if ModeInterp then
  begin
    InterpRtText := ReadWholeFile(BridgeRoot + '/runtime/fpc_pir_rt_interp.pir');
    PirOut := ReadWholeFile(TmpPir);
    InterpPir := TmpDir + '/interp.pir';
    WriteWholeFile(InterpPir, MergeInterpPir(TargetTriple, InterpRtText, PirOut));
    Cmd := ShellQuote(PircPath) + ' --interp ' + OptLevel + ' ' + ShellQuote(InterpPir);
    RC := rt_system_exec(PAnsiChar(Cmd));
    CleanupAndHalt(RC);
  end;

  { -S / --emit-asm }
  if ModeEmitAsm then
  begin
    if OutPath = '' then OutPath := ChangeFileExt(SrcFile, '.s');
    Cmd := ShellQuote(PircPath) + ' --target=' + ShellQuote(TargetTriple) + ' ' + OptLevel + ' -S ' + ShellQuote(TmpPir) + ' -o ' + ShellQuote(OutPath);
    RC := rt_system_exec(PAnsiChar(Cmd));
    CleanupAndHalt(RC);
  end;

  { -c (compile to native object file) }
  if ModeCompileObj then
  begin
    if OutPath = '' then OutPath := ChangeFileExt(SrcFile, '.o');
    Cmd := ShellQuote(PircPath) + ' --target=' + ShellQuote(TargetTriple) + ' ' + OptLevel + ' -c ' + ShellQuote(TmpPir) + ' -o ' + ShellQuote(OutPath);
    RC := rt_system_exec(PAnsiChar(Cmd));
    CleanupAndHalt(RC);
  end;

  { Default: compile to native executable and link with target-keyed runtime objs }
  if OutPath = '' then OutPath := ChangeFileExt(SrcFile, '');
  TmpObj := TmpDir + '/out.o';
  Cmd := ShellQuote(PircPath) + ' --target=' + ShellQuote(TargetTriple) + ' ' + OptLevel + ' -c ' + ShellQuote(TmpPir) + ' -o ' + ShellQuote(TmpObj);
  RC := rt_system_exec(PAnsiChar(Cmd));
  if RC <> 0 then
    CleanupAndHalt(RC);

  CcBin := GetEnvironmentVariable('CC');
  if CcBin = '' then CcBin := 'cc';
  ArchFlags := '';
  if TInfo.OS = 'macos' then
  begin
    if TInfo.Arch = 'aarch64' then ArchFlags := ' -arch arm64'
    else if TInfo.Arch = 'x86_64' then ArchFlags := ' -arch x86_64';
  end;

  { Ensure target-keyed runtime object files exist in BridgeRoot/build/boot/ }
  ForceDirectories(BridgeRoot + '/build/boot');
  SafeTriple := PirSanitizeName(TargetTriple);
  RtObj := BridgeRoot + '/build/boot/fpc_pir_rt_' + SafeTriple + '.o';
  PirRtObj := BridgeRoot + '/build/boot/pir_rt_' + SafeTriple + '.o';
  PirOsObj := BridgeRoot + '/build/boot/pir_os_' + SafeTriple + '.o';

  if not EnsureCObjUpToDate(CcBin, ArchFlags, '-std=c99 -O2 -Wall -Wextra -Werror',
                            BridgeRoot + '/runtime/fpc_pir_rt.c', RtObj) then
    CleanupAndHalt(1);
  if not EnsureCObjUpToDate(CcBin, ArchFlags, '-std=c99 -O2',
                            RepoRoot + '/runtime/pir_rt.c', PirRtObj) then
    CleanupAndHalt(1);
  if TInfo.RtPal <> '' then
  begin
    PirOsSrc := RepoRoot + '/' + TInfo.RtPal;
    if not EnsureCObjUpToDate(CcBin, ArchFlags, '-std=c99 -O2', PirOsSrc, PirOsObj) then
      CleanupAndHalt(1);
  end
  else
    PirOsObj := '';

  { Compile & collect user unit .o files and cached RTL .o files }
  LinkObjs := ShellQuote(TmpObj);
  if not CompileAndCollectUnitObjs(OutUnitDir, PircPath, TargetTriple, OptLevel, LinkObjs) then
    CleanupAndHalt(1);
  if not CompileAndCollectUnitObjs(RtlCacheDir, PircPath, TargetTriple, '-O1', LinkObjs) then
    CleanupAndHalt(1);

  { Gate link libraries on PAL }
  if TInfo.Pal = 'posix' then
    PalLibs := ' -lpthread -lm'
  else if TInfo.Pal = 'win32' then
    PalLibs := ' -lm'
  else
    PalLibs := '';

  { Link final executable }
  Cmd := ShellQuote(CcBin) + ArchFlags + ' ' + LinkObjs
       + ' ' + ShellQuote(RtObj) + ' ' + ShellQuote(PirRtObj);
  if PirOsObj <> '' then
    Cmd := Cmd + ' ' + ShellQuote(PirOsObj);
  Cmd := Cmd + ExtraLibs + PalLibs + ' -o ' + ShellQuote(OutPath);
  RC := rt_system_exec(PAnsiChar(Cmd));
  CleanupAndHalt(RC);
end.
