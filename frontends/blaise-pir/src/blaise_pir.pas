{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}

program blaise_pir;

{ Zero-upstream-edits Blaise -> PIR v1.0.0 HIR compiler driver.

  Links directly against unmodified upstream Blaise frontend units
  (uLexer, uParser, uAST, uSymbolTable, uSemantic, uUnitLoader, blaise.codegen)
  and drives TCodeGenPIR through Blaise's ICodeGen interface. }

uses
  SysUtils, Classes, contnrs, strutils,
  uLexer, uParser, uAST, uSymbolTable, uSemantic, uUnitLoader,
  uUnitInterface, uSemanticExport, uSemanticImport, uASTDump,
  blaise.codegen, blaise.codegen.target, blaise.codegen.driver,
  blaise.pir.writer, blaise.codegen.pir;

type
  TOutputMode = (
    omExecutable,
    omEmitPir,
    omDumpAst,
    omVerifyHir,
    omInterp,
    omEmitAsm,
    omEmitObj
  );

  TPirTargetInfo = record
    Triple:      string;
    Arch:        string;
    OS:          string;
    Abi:         string;
    ObjFormat:   string;
    Pal:         string;
    RtPal:       string;
    PtrBytes:    Int;
    IsBigEndian: Boolean;
  end;

function DirOfPath(const APath: string): string;
var
  I: Int;
begin
  Result := '';
  for I := Length(APath) - 1 downto 0 do
    if (Copy(APath, I, 1) = '/') or (Copy(APath, I, 1) = '\') then
    begin
      Result := Copy(APath, 0, I);
      Exit;
    end;
end;

function JoinPath(const A, B: string): string;
begin
  if A = '' then Exit(B);
  if Copy(A, Length(A) - 1, 1) = '/' then
    Result := A + B
  else
    Result := A + '/' + B;
end;

function StartsWithStr(const S, Prefix: string): Boolean;
begin
  Result := (Length(S) >= Length(Prefix)) and (Copy(S, 0, Length(Prefix)) = Prefix);
end;

function AfterPrefix(const S, Prefix: string): string;
begin
  Result := Copy(S, Length(Prefix), Length(S) - Length(Prefix));
end;

function RunCmd(const AExe: string; AArgs: TStringList; out AOut: string): Int;
begin
  Result := RunProcess(AExe, AArgs, AOut);
end;

procedure PrintHelp;
begin
  WriteLn('blaise-pir — Zero-upstream-edits Blaise ICodeGen -> PIR v1.0.0 Compiler');
  WriteLn('');
  WriteLn('Usage:');
  WriteLn('  blaise-pir [options] <file.pas> [-o <output>]');
  WriteLn('  blaise-pir [options] --source <file.pas> --output <output>');
  WriteLn('');
  WriteLn('Options:');
  WriteLn('  --emit-pir             Emit PIR v1.0.0 HIR text (stdout or -o <file>)');
  WriteLn('  --dump-ast             Dump semantically analyzed Blaise AST and exit');
  WriteLn('  --verify-hir           Verify emitted PIR HIR using pirc --verify-hir');
  WriteLn('  --interp               Execute via pirc --interp (with PIR interp runtime)');
  WriteLn('  -S, --emit-asm         Emit target assembly via pirc');
  WriteLn('  -c                     Emit native object file (.o)');
  WriteLn('  -O0 | -O1 | -O2 | -O3  Optimization level for pirc (default: -O0)');
  WriteLn('  --target=<triple>      PIR target triple (default: pirc host triple)');
  WriteLn('  --unit-path=<dir>      Add unit search directory (repeatable)');
  WriteLn('  -d, --define <sym>     Define conditional compilation symbol');
  WriteLn('  --pirc=<path>          Override pirc binary path (or set $PIRC)');
  WriteLn('  -g, --debug            Emit PIR .loc/.dbg_* debug info and enable debug mode');
  WriteLn('  -o, --output <path>    Output file path');
  WriteLn('  -l<lib>                Link extra library');
  WriteLn('  -h, --help             Show this help');
end;

function ResolveDefaultRoot: string;
var
  ExeDir, Parent1, Parent2, Parent3: string;
begin
  { Expected binary location: <repo>/frontends/blaise-pir/bin/blaise-pir }
  ExeDir := DirOfPath(ExpandFileName(ParamStr(0)));
  Parent1 := DirOfPath(ExeDir);   { frontends/blaise-pir }
  Parent2 := DirOfPath(Parent1);  { frontends }
  Parent3 := DirOfPath(Parent2);  { <repo> }
  if FileExists(JoinPath(Parent3, 'docs/PIR.md')) then
    Exit(Parent3);
  Result := GetCurrentDir();
end;

function ResolvePircPath(const AExplicit, ARoot: string): string;
var
  EnvP, Cand: string;
begin
  if AExplicit <> '' then Exit(AExplicit);
  EnvP := GetEnvironmentVariable('PIRC');
  if EnvP <> '' then Exit(EnvP);
  Cand := JoinPath(ARoot, 'build/pirc');
  if FileExists(Cand) then Exit(Cand);
  Cand := JoinPath(ARoot, 'build/pirc-san');
  if FileExists(Cand) then Exit(Cand);
  Result := 'pirc';
end;

function SafeTripleName(const ATriple: string): string;
var
  I: Int;
  B: Byte;
begin
  Result := '';
  for I := 0 to Length(ATriple) - 1 do
  begin
    B := ATriple[I];
    if ((B >= 97) and (B <= 122)) or   { a..z }
       ((B >= 65) and (B <= 90)) or    { A..Z }
       ((B >= 48) and (B <= 57)) or    { 0..9 }
       (B = 95) or (B = 45) then       { _ or - }
      Result := Result + Copy(ATriple, I, 1)
    else
      Result := Result + '_';
  end;
end;

function ResolveCCPath: string;
var
  EnvCC: string;
begin
  EnvCC := GetEnvironmentVariable('CC');
  if EnvCC <> '' then Exit(EnvCC);
  Result := 'cc';
end;

function QueryPircTargetInfo(const APircPath, AReqTriple: string;
                             out AInfo: TPirTargetInfo;
                             out AErr: string): Boolean;
var
  Args, Lines: TStringList;
  OutText, Line, Val: string;
  I, RC: Int;
begin
  AErr := '';
  AInfo.Triple := '';
  AInfo.Arch := '';
  AInfo.OS := '';
  AInfo.Abi := '';
  AInfo.ObjFormat := '';
  AInfo.Pal := '';
  AInfo.RtPal := '';
  AInfo.PtrBytes := 8;
  AInfo.IsBigEndian := False;

  Args := TStringList.Create();
  try
    if AReqTriple <> '' then
      Args.Add('--target=' + AReqTriple);
    Args.Add('--print-target-info');
    RC := RunCmd(APircPath, Args, OutText);
    if RC <> 0 then
    begin
      if OutText <> '' then
        AErr := 'blaise-pir: ' + Trim(OutText)
      else
        AErr := 'blaise-pir: unsupported target ''' + AReqTriple + '''';
      Exit(False);
    end;
  finally
    Args.Free();
  end;

  Lines := TStringList.Create();
  try
    Lines.Text := OutText;
    for I := 0 to Lines.Count - 1 do
    begin
      Line := Trim(Lines.Strings[I]);
      if StartsWithStr(Line, 'triple=') then
        AInfo.Triple := AfterPrefix(Line, 'triple=')
      else if StartsWithStr(Line, 'arch=') then
        AInfo.Arch := AfterPrefix(Line, 'arch=')
      else if StartsWithStr(Line, 'os=') then
        AInfo.OS := AfterPrefix(Line, 'os=')
      else if StartsWithStr(Line, 'abi=') then
        AInfo.Abi := AfterPrefix(Line, 'abi=')
      else if StartsWithStr(Line, 'obj_format=') then
        AInfo.ObjFormat := AfterPrefix(Line, 'obj_format=')
      else if StartsWithStr(Line, 'pal=') then
        AInfo.Pal := AfterPrefix(Line, 'pal=')
      else if StartsWithStr(Line, 'rt_pal=') then
        AInfo.RtPal := AfterPrefix(Line, 'rt_pal=')
      else if StartsWithStr(Line, 'ptr_bytes=') then
      begin
        Val := AfterPrefix(Line, 'ptr_bytes=');
        if Val = '2' then AInfo.PtrBytes := 2
        else if Val = '4' then AInfo.PtrBytes := 4
        else AInfo.PtrBytes := 8;
      end
      else if StartsWithStr(Line, 'endian=') then
        AInfo.IsBigEndian := (AfterPrefix(Line, 'endian=') = 'big');
    end;
  finally
    Lines.Free();
  end;

  if (AInfo.Triple = '') or (AInfo.Arch = '') or (AInfo.OS = '') then
  begin
    AErr := 'blaise-pir: malformed --print-target-info output from ' + APircPath;
    Exit(False);
  end;
  Result := True;
end;

procedure AppendMacOSArchFlags(AArgs: TStringList; const AInfo: TPirTargetInfo);
begin
  if AInfo.OS = 'macos' then
  begin
    if AInfo.Arch = 'aarch64' then
    begin
      AArgs.Add('-arch');
      AArgs.Add('arm64');
    end
    else if AInfo.Arch = 'x86_64' then
    begin
      AArgs.Add('-arch');
      AArgs.Add('x86_64');
    end;
  end;
end;

function CompileCObjectIfNeeded(const ASrcC, AExtraDep1, AExtraDep2, AObjPath: string;
                                const AInfo: TPirTargetInfo;
                                out AErr: string): Boolean;
var
  Args: TStringList;
  OutText, TmpObjPath: string;
  RC: Int;
  ObjAge: Int64;
begin
  AErr := '';
  if FileExists(AObjPath) then
  begin
    ObjAge := FileAge(AObjPath);
    if (ObjAge >= FileAge(ASrcC)) and
       ((AExtraDep1 = '') or (not FileExists(AExtraDep1)) or (ObjAge >= FileAge(AExtraDep1))) and
       ((AExtraDep2 = '') or (not FileExists(AExtraDep2)) or (ObjAge >= FileAge(AExtraDep2))) then
      Exit(True);
  end;
  ForceDirectories(DirOfPath(AObjPath));
  TmpObjPath := AObjPath + '.tmp.' + IntToStr(GetProcessID());
  Args := TStringList.Create();
  try
    Args.Add('-std=c99');
    Args.Add('-O2');
    AppendMacOSArchFlags(Args, AInfo);
    Args.Add('-c');
    Args.Add(ASrcC);
    Args.Add('-o');
    Args.Add(TmpObjPath);
    RC := RunCmd(ResolveCCPath(), Args, OutText);
    if RC <> 0 then
    begin
      DeleteFile(TmpObjPath);
      AErr := 'cc failed compiling ' + ASrcC + ': ' + OutText;
      Exit(False);
    end;
  finally
    Args.Free();
  end;
  if not RenameFile(TmpObjPath, AObjPath) then
  begin
    DeleteFile(TmpObjPath);
    if not FileExists(AObjPath) then
    begin
      AErr := 'failed to install cached object ' + AObjPath;
      Exit(False);
    end;
  end;
  Result := True;
end;

var
  Mode: TOutputMode;
  SourceFile, OutputFile, TargetTriple, OptLevel, PircPath: string;
  DebugMode: Boolean;
  UnitPaths, Defines, ExtraLibs: TStringList;
  I, J, RC: Int;
  Arg, NextArg, RepoRoot, FrontendDir, StdlibDir, PirText, InterpRtPath, InterpRtText: string;
  SrcSL, OutSL: TStringList;
  Lexer: TLexer;
  Parser: TParser;
  Prog: TProgram;
  TopUnit: TUnit;
  IsUnitMode: Boolean;
  Semantic: TSemanticAnalyser;
  Loader: TUnitLoader;
  Units, UnitIfaces: TObjectList;
  CGObj: TCodeGenPIR;
  CG: ICodeGen;
  TmpBase, TmpPir, TmpAsm, TmpObj, RtCacheDir, SafeTriple: string;
  BlaiseRtC, PirRtC, PirOsC, PirOsH, PirOsInc: string;
  BlaiseRtObj, PirRtObj, PirOsObj: string;
  Args: TStringList;
  CmdOut, ErrMsg: string;
  TargetDesc: TTargetDesc;
  TInfo: TPirTargetInfo;
begin
  Mode := omExecutable;
  SourceFile := '';
  OutputFile := '';
  TargetTriple := '';
  OptLevel := '-O0';
  PircPath := '';
  DebugMode := False;
  UnitPaths := TStringList.Create();
  Defines := TStringList.Create();
  ExtraLibs := TStringList.Create();

  try
    I := 1;
    while I <= ParamCount() do
    begin
      Arg := ParamStr(I);
      if (Arg = '-h') or (Arg = '--help') then
      begin
        PrintHelp();
        Halt(0);
      end
      else if Arg = '--emit-pir' then
        Mode := omEmitPir
      else if Arg = '--dump-ast' then
        Mode := omDumpAst
      else if Arg = '--verify-hir' then
        Mode := omVerifyHir
      else if Arg = '--interp' then
        Mode := omInterp
      else if (Arg = '-S') or (Arg = '--emit-asm') then
        Mode := omEmitAsm
      else if Arg = '-c' then
        Mode := omEmitObj
      else if (Arg = '-O0') or (Arg = '-O1') or (Arg = '-O2') or (Arg = '-O3') then
        OptLevel := Arg
      else if (Arg = '-g') or (Arg = '--debug') then
        DebugMode := True
      else if (Arg = '--source') and (I < ParamCount()) then
      begin
        I := I + 1;
        SourceFile := ParamStr(I);
      end
      else if StartsWithStr(Arg, '--source=') then
        SourceFile := AfterPrefix(Arg, '--source=')
      else if ((Arg = '-o') or (Arg = '--output')) and (I < ParamCount()) then
      begin
        I := I + 1;
        OutputFile := ParamStr(I);
      end
      else if StartsWithStr(Arg, '--output=') then
        OutputFile := AfterPrefix(Arg, '--output=')
      else if (Arg = '--target') and (I < ParamCount()) then
      begin
        I := I + 1;
        TargetTriple := CanonicalPirTriple(ParamStr(I));
      end
      else if StartsWithStr(Arg, '--target=') then
        TargetTriple := CanonicalPirTriple(AfterPrefix(Arg, '--target='))
      else if (Arg = '--pirc') and (I < ParamCount()) then
      begin
        I := I + 1;
        PircPath := ParamStr(I);
      end
      else if StartsWithStr(Arg, '--pirc=') then
        PircPath := AfterPrefix(Arg, '--pirc=')
      else if (Arg = '--unit-path') and (I < ParamCount()) then
      begin
        I := I + 1;
        UnitPaths.Add(ParamStr(I));
      end
      else if StartsWithStr(Arg, '--unit-path=') then
        UnitPaths.Add(AfterPrefix(Arg, '--unit-path='))
      else if StartsWithStr(Arg, '-I') and (Length(Arg) > 2) then
        UnitPaths.Add(AfterPrefix(Arg, '-I'))
      else if ((Arg = '-d') or (Arg = '--define')) and (I < ParamCount()) then
      begin
        I := I + 1;
        Defines.Add(ParamStr(I));
      end
      else if StartsWithStr(Arg, '-l') and (Length(Arg) > 2) then
        ExtraLibs.Add(AfterPrefix(Arg, '-l'))
      else if StartsWithStr(Arg, '-') then
      begin
        WriteLn(StdErr, 'blaise-pir: unknown option: ', Arg);
        Halt(1);
      end
      else
        SourceFile := Arg;
      I := I + 1;
    end;

    if SourceFile = '' then
    begin
      PrintHelp();
      Halt(1);
    end;
    if not FileExists(SourceFile) then
    begin
      WriteLn(StdErr, 'blaise-pir: file not found: ', SourceFile);
      Halt(1);
    end;

    RepoRoot := ResolveDefaultRoot();
    FrontendDir := JoinPath(RepoRoot, 'frontends/blaise-pir');
    PircPath := ResolvePircPath(PircPath, RepoRoot);

    if not QueryPircTargetInfo(PircPath, TargetTriple, TInfo, ErrMsg) then
    begin
      WriteLn(StdErr, ErrMsg);
      Halt(1);
    end;
    if (TInfo.PtrBytes <> 8) or TInfo.IsBigEndian then
    begin
      WriteLn(StdErr, 'blaise-pir: unsupported target ''', TInfo.Triple,
              ''': blaise-pir requires a 64-bit little-endian target');
      Halt(1);
    end;
    TargetTriple := TInfo.Triple;

    { Add source file's own directory and upstream Blaise stdlib to unit search paths }
    NextArg := DirOfPath(ExpandFileName(SourceFile));
    if (NextArg <> '') and (UnitPaths.IndexOf(NextArg) < 0) then
      UnitPaths.Add(NextArg);
    StdlibDir := JoinPath(FrontendDir, 'build/upstream/blaise/stdlib/src/main/pascal');
    if DirectoryExists(StdlibDir) and (UnitPaths.IndexOf(StdlibDir) < 0) then
      UnitPaths.Add(StdlibDir);

    { Seed Blaise target predefines from pirc --print-target-info }
    MakeTarget(osMacOS, cpuArm64, TargetDesc);
    if TInfo.OS = 'linux' then TargetDesc.OS := osLinux
    else if (TInfo.OS = 'freebsd') or (TInfo.OS = 'openbsd')
         or (TInfo.OS = 'netbsd') or (TInfo.OS = 'dragonfly') then TargetDesc.OS := osFreeBSD
    else if TInfo.OS = 'windows' then TargetDesc.OS := osWindows
    else if TInfo.OS = 'macos' then TargetDesc.OS := osMacOS
    else TargetDesc.OS := osLinux;
    if TInfo.Arch = 'x86_64' then
      TargetDesc.CPU := cpuX86_64
    else if TInfo.PtrBytes <= 4 then
      TargetDesc.CPU := cpuI386
    else
      TargetDesc.CPU := cpuArm64;
    GTarget := TargetDesc;

    { Inject target OS and CPU conditional symbols into Defines so TLexer and
      TUnitLoader replace the host-seeded predefines via TLexer.ApplyDefines. }
    case TargetDesc.OS of
      osFreeBSD: Defines.Add('FREEBSD');
      osWindows: Defines.Add('WINDOWS');
      osMacOS:   Defines.Add('DARWIN');
    else
      Defines.Add('LINUX');
    end;
    if TargetDesc.OS <> osWindows then
      Defines.Add('UNIX');
    if TInfo.Arch = 'aarch64' then
    begin
      Defines.Add('CPUARM64');
      Defines.Add('CPUAARCH64');
    end
    else if TInfo.Arch = 'x86_64' then
    begin
      Defines.Add('CPUX86_64');
      Defines.Add('CPUAMD64');
    end
    else if TInfo.Arch = 'riscv64' then
      Defines.Add('CPURISCV64');

    { ---- Stage 1: Parse with unmodified upstream Blaise TLexer + TParser ---- }
    SrcSL := TStringList.Create();
    Lexer := nil;
    Parser := nil;
    Prog := nil;
    TopUnit := nil;
    Semantic := nil;
    Loader := nil;
    Units := nil;
    UnitIfaces := nil;
    try
      SrcSL.LoadFromFile(SourceFile);
      Lexer := TLexer.Create(SrcSL.Text, SourceFile);
      if Defines.Count > 0 then
        Lexer.ApplyDefines(Defines);
      if (TInfo.Arch <> 'aarch64') and (TInfo.Arch <> 'x86_64') then
        Lexer.ClearCPUDefines();
      Parser := TParser.Create(Lexer);
      IsUnitMode := Parser.IsUnitTopLevel();
      if IsUnitMode then
      begin
        TopUnit := Parser.ParseUnit();
        TopUnit.SourceFile := ExpandFileName(SourceFile);
      end
      else
        Prog := Parser.Parse();

      { ---- Stage 2: Load units & run unmodified upstream TSemanticAnalyser ---- }
      Semantic := TSemanticAnalyser.Create();
      if IsUnitMode and ((TopUnit.UsedUnits.Count > 0) or (TopUnit.ImplUsedUnits.Count > 0)) then
      begin
        Loader := TUnitLoader.Create(UnitPaths, Defines);
        Units := Loader.LoadAllForRoot(TopUnit);
      end
      else if (Prog <> nil) and (Prog.UsedUnits.Count > 0) then
      begin
        Loader := TUnitLoader.Create(UnitPaths, Defines);
        Units := Loader.LoadAll(Prog.UsedUnits);
      end;

      if Units <> nil then
      begin
        UnitIfaces := TObjectList.Create(True);
        for I := 0 to Units.Count - 1 do
        begin
          Semantic.AnalyseUnitForExport(TUnit(Units.Items[I]));
          UnitIfaces.Add(ExportUnitInterface(TUnit(Units.Items[I]), UnitIfaces,
                                             Semantic.GetSymbolTable()));
          Semantic.RegisterUnitIface(TUnitInterface(UnitIfaces.Items[UnitIfaces.Count - 1]));
        end;
      end;

      if IsUnitMode then
        Semantic.AnalyseUnitForExport(TopUnit)
      else
        Semantic.Analyse(Prog);

      if Mode = omDumpAst then
      begin
        if IsUnitMode then DumpUnit(TopUnit)
        else DumpProgram(Prog);
        Halt(0);
      end;

      { Collect `external 'lib'` link libraries from program and units }
      if (Prog <> nil) and (Prog.LinkLibs <> nil) then
        for I := 0 to Prog.LinkLibs.Count - 1 do
          if ExtraLibs.IndexOf(TLinkLibDecl(Prog.LinkLibs.Items[I]).LibName) < 0 then
            ExtraLibs.Add(TLinkLibDecl(Prog.LinkLibs.Items[I]).LibName);
      if Units <> nil then
        for I := 0 to Units.Count - 1 do
          if TUnit(Units.Items[I]).LinkLibs <> nil then
            for J := 0 to TUnit(Units.Items[I]).LinkLibs.Count - 1 do
              if ExtraLibs.IndexOf(TLinkLibDecl(TUnit(Units.Items[I]).LinkLibs.Items[J]).LibName) < 0 then
                ExtraLibs.Add(TLinkLibDecl(TUnit(Units.Items[I]).LinkLibs.Items[J]).LibName);

      { ---- Stage 3: Emit PIR v1.0.0 HIR via TCodeGenPIR (ICodeGen) ---- }
      CGObj := TCodeGenPIR.Create();
      CGObj.SetTargetTriple(TargetTriple);
      CGObj.SetSourceFile(ExpandFileName(SourceFile));
      CGObj.SetEmitLocs(DebugMode);
      CGObj.SetDebugMode(DebugMode);
      CG := CGObj; { bind through upstream blaise.codegen.ICodeGen interface }

      if IsUnitMode then
      begin
        CG.SetSymbolTable(Semantic.GetSymbolTable());
        if Units <> nil then
          for I := 0 to Units.Count - 1 do
            CG.AppendUnit(TUnit(Units.Items[I]));
        CG.AppendUnit(TopUnit);
      end
      else if (Units <> nil) and (Units.Count > 0) then
      begin
        CG.SetSymbolTable(Prog.SymbolTable);
        for I := 0 to Units.Count - 1 do
          CG.AppendUnit(TUnit(Units.Items[I]));
        CG.AppendProgram(Prog);
      end
      else
      begin
        CG.SetSymbolTable(Prog.SymbolTable);
        CG.Generate(Prog);
      end;
      PirText := CG.GetOutput();
    except
      on E: Exception do
      begin
        WriteLn(StdErr, 'blaise-pir error [', Exception(E).ClassName, ']: ', Exception(E).Message);
        Halt(1);
      end;
    end;

    { ---- Stage 4: Output / Verify / Interp / Assemble / Link via pirc ---- }
    if Mode = omEmitPir then
    begin
      if OutputFile <> '' then
      begin
        OutSL := TStringList.Create();
        try
          OutSL.Text := PirText;
          OutSL.SaveToFile(OutputFile);
        finally
          OutSL.Free();
        end;
      end
      else
        Write(PirText);
      Halt(0);
    end;

    TmpBase := JoinPath(GetTempDir(), 'blaise_pir_' + IntToStr(GetProcessID()));
    TmpPir  := TmpBase + '.pir';
    TmpAsm  := TmpBase + '.s';
    TmpObj  := TmpBase + '.o';

    if Mode = omInterp then
    begin
      InterpRtPath := JoinPath(FrontendDir, 'runtime/blaise_pir_rt_interp.pir');
      if FileExists(InterpRtPath) then
      begin
        OutSL := TStringList.Create();
        try
          OutSL.LoadFromFile(InterpRtPath);
          InterpRtText := OutSL.Text;
        finally
          OutSL.Free();
        end;
        PirText := PirText + #10 + InterpRtText;
      end;
    end;

    OutSL := TStringList.Create();
    try
      OutSL.Text := PirText;
      OutSL.SaveToFile(TmpPir);
    finally
      OutSL.Free();
    end;

    if Mode = omVerifyHir then
    begin
      Args := TStringList.Create();
      try
        Args.Add('--verify-hir');
        Args.Add(TmpPir);
        RC := RunCmd(PircPath, Args, CmdOut);
        if CmdOut <> '' then Write(StdErr, CmdOut);
        DeleteFile(TmpPir);
        Halt(RC);
      finally
        Args.Free();
      end;
    end;

    if Mode = omInterp then
    begin
      Args := TStringList.Create();
      try
        Args.Add('--interp');
        Args.Add(OptLevel);
        Args.Add(TmpPir);
        RC := RunCmd(PircPath, Args, CmdOut);
        if CmdOut <> '' then Write(CmdOut);
        DeleteFile(TmpPir);
        Halt(RC);
      finally
        Args.Free();
      end;
    end;

    if Mode = omEmitObj then
    begin
      if OutputFile = '' then OutputFile := ChangeFileExt(SourceFile, '.o');
      Args := TStringList.Create();
      try
        Args.Add('-c');
        Args.Add('--target=' + TargetTriple);
        Args.Add(OptLevel);
        Args.Add(TmpPir);
        Args.Add('-o');
        Args.Add(OutputFile);
        RC := RunCmd(PircPath, Args, CmdOut);
        DeleteFile(TmpPir);
        if RC <> 0 then
        begin
          WriteLn(StdErr, 'pirc -c failed (exit ', RC, '): ', CmdOut);
          Halt(1);
        end;
      finally
        Args.Free();
      end;
      Halt(0);
    end;

    { Compile PIR -> target assembly via pirc }
    if (Mode = omEmitAsm) and (OutputFile <> '') then
      TmpAsm := OutputFile;
    Args := TStringList.Create();
    try
      Args.Add('-S');
      Args.Add('--target=' + TargetTriple);
      Args.Add(OptLevel);
      Args.Add(TmpPir);
      Args.Add('-o');
      Args.Add(TmpAsm);
      RC := RunCmd(PircPath, Args, CmdOut);
      if RC <> 0 then
      begin
        WriteLn(StdErr, 'pirc failed (exit ', RC, '): ', CmdOut);
        DeleteFile(TmpPir);
        Halt(1);
      end;
    finally
      Args.Free();
    end;
    DeleteFile(TmpPir);

    if Mode = omEmitAsm then
    begin
      if OutputFile = '' then
      begin
        OutSL := TStringList.Create();
        try
          OutSL.LoadFromFile(TmpAsm);
          Write(OutSL.Text);
        finally
          OutSL.Free();
        end;
        DeleteFile(TmpAsm);
      end;
      Halt(0);
    end;

    { Native executable link: assemble TmpAsm + link with cached C runtime + pir_rt.c + PAL }
    if OutputFile = '' then OutputFile := ChangeFileExt(SourceFile, '');
    if TInfo.RtPal = '' then
    begin
      WriteLn(StdErr, 'blaise-pir: pirc --print-target-info returned empty rt_pal for target ', TInfo.Triple);
      DeleteFile(TmpAsm);
      Halt(1);
    end;
    SafeTriple  := SafeTripleName(TargetTriple);
    RtCacheDir  := JoinPath(FrontendDir, 'build/rt_cache');
    BlaiseRtC   := JoinPath(FrontendDir, 'runtime/blaise_pir_rt.c');
    PirRtC      := JoinPath(RepoRoot, 'runtime/pir_rt.c');
    PirOsC      := JoinPath(RepoRoot, TInfo.RtPal);
    PirOsH      := JoinPath(RepoRoot, 'runtime/pir_os.h');
    PirOsInc    := JoinPath(RepoRoot, 'runtime/pir_os_common.inc');
    BlaiseRtObj := JoinPath(RtCacheDir, 'blaise_pir_rt_' + SafeTriple + '.o');
    PirRtObj    := JoinPath(RtCacheDir, 'pir_rt_' + SafeTriple + '.o');
    PirOsObj    := JoinPath(RtCacheDir, 'pir_os_' + SafeTriple + '.o');

    if not CompileCObjectIfNeeded(BlaiseRtC, JoinPath(RepoRoot, 'frontends/common/pir_rt_common.h'), PirOsH, BlaiseRtObj, TInfo, ErrMsg) then
    begin
      WriteLn(StdErr, ErrMsg);
      DeleteFile(TmpAsm);
      Halt(1);
    end;
    if not CompileCObjectIfNeeded(PirRtC, '', '', PirRtObj, TInfo, ErrMsg) then
    begin
      WriteLn(StdErr, ErrMsg);
      DeleteFile(TmpAsm);
      Halt(1);
    end;
    if not CompileCObjectIfNeeded(PirOsC, PirOsH, PirOsInc, PirOsObj, TInfo, ErrMsg) then
    begin
      WriteLn(StdErr, ErrMsg);
      DeleteFile(TmpAsm);
      Halt(1);
    end;

    Args := TStringList.Create();
    try
      AppendMacOSArchFlags(Args, TInfo);
      Args.Add(TmpAsm);
      Args.Add(BlaiseRtObj);
      Args.Add(PirRtObj);
      Args.Add(PirOsObj);
      if TInfo.Pal = 'posix' then
        Args.Add('-lpthread');
      if (TInfo.Pal <> 'win32') and (TInfo.Pal <> 'baremetal') and (TInfo.Pal <> 'uefi') then
        Args.Add('-lm');
      for I := 0 to ExtraLibs.Count - 1 do
        if not SameText(ExtraLibs.Strings[I], 'c') then
          Args.Add('-l' + ExtraLibs.Strings[I]);
      Args.Add('-o');
      Args.Add(OutputFile);
      RC := RunCmd(ResolveCCPath(), Args, CmdOut);
      DeleteFile(TmpAsm);
      if RC <> 0 then
      begin
        WriteLn(StdErr, 'link failed (exit ', RC, '): ', CmdOut);
        Halt(1);
      end;
    finally
      Args.Free();
    end;
  finally
    UnitPaths.Free();
    Defines.Free();
    ExtraLibs.Free();
  end;
end.
