{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}

unit blaise.pir.writer;

{ PIR v1.0.0 text writer, symbol formatting, literal escaping, and
  deduplicated module-level registries (types, sigs, externs, string literals,
  globals, and functions). }

interface

uses
  SysUtils, Classes, strutils, uStrCompat;

type
  TPIRWriter = class
  private
    FTargetTriple: string;
    FFiles:        TStringList;
    FTypes:        TStringBuilder;
    FTypeNames:    TStringList;
    FSigs:         TStringBuilder;
    FSigNames:     TStringList;
    FExterns:      TStringBuilder;
    FExternNames:  TStringList;
    FStrLits:      TStringBuilder;
    FStrMap:       TStringList;   { raw text -> symbol name (without @) }
    FCstrMap:      TStringList;
    FGlobals:      TStringBuilder;
    FGlobalNames:  TStringList;
    FDbg:          TStringBuilder;
    FDbgNames:     TStringList;
    FFuncs:        TStringBuilder;
    FTmpCounter:   Int;
    FLabelCounter: Int;
    FStrCounter:   Int;
    FCStrCounter:  Int;
    FDbgCounter:   Int;
  public
    constructor Create;
    destructor Destroy; override;

    procedure Reset;
    procedure SetTargetTriple(const ATriple: string);
    function  GetTargetTriple: string;
    property  TargetTriple: string read FTargetTriple;
    function  AddSourceFile(const APath: string): Int;

    function  FreshTmp(const APrefix: string = 't'): string;
    function  FreshLabel(const APrefix: string = 'L'): string;
    function  FreshDbgId(const APrefix: string = 'd'): string;
    procedure ResetFuncCounters;
    procedure SaveFuncCounters(out ATmp, ALbl: Int);
    procedure RestoreFuncCounters(ATmp, ALbl: Int);

    { Deduplicated declarations }
    procedure DeclareType(const AName, ADeclLine: string);
    procedure DeclareSig(const AName, AParamsAndRet: string);
    procedure DeclareExternFunc(const ASym, ASigLine: string);
    procedure DeclareExternGlobal(const ASym, ADeclLine: string);
    procedure DeclareDbg(const AId, ADeclLine: string);
    function  HasGlobal(const ASym: string): Boolean;
    procedure NoteGlobal(const ASym: string);
    procedure EmitGlobalLine(const ALine: string);
    procedure EmitFuncLine(const ALine: string);
    procedure EmitFuncRaw(const AText: string);
    procedure EmitFuncBlank;

    { Intern an immortal Blaise UTF-8 string with 24-byte header:
        [-24] Capacity:i64, [-16] pad:i32, [-12] RefCount:i32 (-1), [-8] Length:i64
      Returns the PIR global label name WITHOUT leading '@' (e.g. '__str_0').
      The Blaise string data pointer is at offset +24 from this label. }
    function  InternBlaiseString(const AText: string): string;
    { Intern a plain NUL-terminated C string; returns label without '@'. }
    function  InternCString(const AText: string): string;

    function  BuildOutput: string;
  end;

{ Format a PIR module symbol with leading '@'. Strips any leading '$' from
  legacy Blaise internal names and quotes names containing non-ident chars. }
function PirSym(const AName: string): string;
{ Strip leading '$' if present and return raw symbol name (without '@'). }
function RawSymName(const AName: string): string;
{ Escape bytes of S for a PIR double-quoted string literal (without outer quotes). }
function PirEscapeStr(const S: string): string;
{ Normalize a Blaise float literal string (including NaN/Inf and integer-form
  floats) to valid PIR v1.0.0 float literal syntax. }
function FormatPirFloatLit(const S: string): string;
{ Convert a Blaise target name or triple to a canonical PIR target triple. }
function CanonicalPirTriple(const ATarget: string): string;

implementation

function IsIdentStart(B: Byte): Boolean;
begin
  Result := ((B >= Ord('A')) and (B <= Ord('Z')))
         or ((B >= Ord('a')) and (B <= Ord('z')))
         or (B = Ord('_'));
end;

function IsIdentChar(B: Byte): Boolean;
begin
  Result := IsIdentStart(B) or ((B >= Ord('0')) and (B <= Ord('9')));
end;

function RawSymName(const AName: string): string;
begin
  Result := AName;
  if (Length(Result) > 0) and (StrAt(Result, 0) = Ord('$')) then
    Result := Copy(Result, 1, Length(Result) - 1);
end;

function PirEscapeStr(const S: string): string;
const
  HexDigits: string = '0123456789abcdef';
var
  SB: TStringBuilder;
  I, N: Int;
  B: Byte;
begin
  SB := TStringBuilder.Create();
  try
    N := Length(S);
    for I := 0 to N - 1 do
    begin
      B := StrAt(S, I);
      if B = 10 then SB.Append('\n')
      else if B = 13 then SB.Append('\r')
      else if B = 9 then SB.Append('\t')
      else if B = 92 then SB.Append('\\')
      else if B = 34 then SB.Append('\"')
      else if B = 0 then SB.Append('\0')
      else if (B < 32) or (B >= 127) then
      begin
        SB.Append('\x');
        SB.Append(Copy(HexDigits, (B shr 4) and 15, 1));
        SB.Append(Copy(HexDigits, B and 15, 1));
      end
      else
        SB.Append(Chr(B));
    end;
    Result := SB.ToString();
  finally
    SB.Free();
  end;
end;

function PirSym(const AName: string): string;
var
  Clean: string;
  I, N: Int;
  NeedsQuote: Boolean;
begin
  Clean := RawSymName(AName);
  N := Length(Clean);
  if N = 0 then
    Exit('@_anon');
  NeedsQuote := not IsIdentStart(StrAt(Clean, 0));
  if not NeedsQuote then
  begin
    for I := 1 to N - 1 do
      if not IsIdentChar(StrAt(Clean, I)) then
      begin
        NeedsQuote := True;
        Break;
      end;
  end;
  if NeedsQuote then
    Result := '@"' + PirEscapeStr(Clean) + '"'
  else
    Result := '@' + Clean;
end;

function FormatPirFloatLit(const S: string): string;
var
  T, L: string;
begin
  T := Trim(S);
  if T = '' then
    Exit('0.0');
  if StrAt(T, 0) = Ord('+') then
    T := Copy(T, 1, Length(T) - 1);
  L := LowerCase(T);
  if (L = 'nan') or (L = 'qnan') or (L = 'snan') then
    Exit('nan');
  if (L = '-nan') or (L = '-qnan') or (L = '-snan') then
    Exit('-nan');
  if (L = 'inf') or (L = 'infinity') then
    Exit('inf');
  if (L = '-inf') or (L = '-infinity') then
    Exit('-inf');
  if (Pos('.', T) < 0) and (Pos('e', T) < 0) and (Pos('E', T) < 0) then
    Result := T + '.0'
  else
    Result := T;
end;

function CanonicalPirTriple(const ATarget: string): string;
var
  L: string;
begin
  L := LowerCase(ATarget);
  if (L = '') or (L = 'macos-arm64') or (L = 'arm64-apple-darwin') then
    Result := 'aarch64-apple-darwin'
  else if (L = 'macos-x86_64') or (L = 'macos-x64') then
    Result := 'x86_64-apple-darwin'
  else if (L = 'linux-x86_64') or (L = 'linux-x64') then
    Result := 'x86_64-unknown-linux-gnu'
  else if (L = 'linux-arm64') then
    Result := 'aarch64-unknown-linux-gnu'
  else if (L = 'freebsd-x86_64') then
    Result := 'x86_64-unknown-freebsd'
  else if (L = 'windows-x86_64') then
    Result := 'x86_64-pc-windows-msvc'
  else
    Result := ATarget;
end;

{ ------------------------------------------------------------------ }
{ TPIRWriter                                                          }
{ ------------------------------------------------------------------ }

constructor TPIRWriter.Create;
begin
  inherited Create();
  FTargetTriple := 'aarch64-apple-darwin';
  FFiles       := TStringList.Create();
  FTypes       := TStringBuilder.Create();
  FTypeNames   := TStringList.Create();
  FTypeNames.CaseSensitive := True;
  FSigs        := TStringBuilder.Create();
  FSigNames    := TStringList.Create();
  FSigNames.CaseSensitive := True;
  FExterns     := TStringBuilder.Create();
  FExternNames := TStringList.Create();
  FExternNames.CaseSensitive := True;
  FStrLits     := TStringBuilder.Create();
  FStrMap      := TStringList.Create();
  FStrMap.CaseSensitive := True;
  FCstrMap     := TStringList.Create();
  FCstrMap.CaseSensitive := True;
  FGlobals     := TStringBuilder.Create();
  FGlobalNames := TStringList.Create();
  FGlobalNames.CaseSensitive := True;
  FDbg         := TStringBuilder.Create();
  FDbgNames    := TStringList.Create();
  FDbgNames.CaseSensitive := True;
  FFuncs       := TStringBuilder.Create();
  FTmpCounter  := 0;
  FLabelCounter := 0;
  FStrCounter  := 0;
  FCStrCounter := 0;
  FDbgCounter  := 0;
end;

destructor TPIRWriter.Destroy;
begin
  FFiles.Free();
  FTypes.Free();
  FTypeNames.Free();
  FSigs.Free();
  FSigNames.Free();
  FExterns.Free();
  FExternNames.Free();
  FStrLits.Free();
  FStrMap.Free();
  FCstrMap.Free();
  FGlobals.Free();
  FGlobalNames.Free();
  FDbg.Free();
  FDbgNames.Free();
  FFuncs.Free();
  inherited Destroy();
end;

procedure TPIRWriter.Reset;
begin
  FFiles.Clear();
  FTypes.Clear();
  FTypeNames.Clear();
  FSigs.Clear();
  FSigNames.Clear();
  FExterns.Clear();
  FExternNames.Clear();
  FStrLits.Clear();
  FStrMap.Clear();
  FCstrMap.Clear();
  FGlobals.Clear();
  FGlobalNames.Clear();
  FDbg.Clear();
  FDbgNames.Clear();
  FFuncs.Clear();
  FTmpCounter   := 0;
  FLabelCounter := 0;
  FStrCounter   := 0;
  FCStrCounter  := 0;
  FDbgCounter   := 0;
end;

procedure TPIRWriter.SetTargetTriple(const ATriple: string);
begin
  FTargetTriple := CanonicalPirTriple(ATriple);
end;

function TPIRWriter.GetTargetTriple: string;
begin
  Result := FTargetTriple;
end;

function TPIRWriter.AddSourceFile(const APath: string): Int;
var
  Idx: Int;
begin
  if APath = '' then
    Exit(-1);
  Idx := FFiles.IndexOf(APath);
  if Idx >= 0 then
    Exit(Idx);
  Result := FFiles.Count;
  FFiles.Add(APath);
end;

function TPIRWriter.FreshTmp(const APrefix: string): string;
begin
  Result := '%' + APrefix + IntToStr(FTmpCounter);
  FTmpCounter := FTmpCounter + 1;
end;

function TPIRWriter.FreshLabel(const APrefix: string): string;
begin
  Result := APrefix + IntToStr(FLabelCounter);
  FLabelCounter := FLabelCounter + 1;
end;

function TPIRWriter.FreshDbgId(const APrefix: string): string;
begin
  Result := '!' + APrefix + IntToStr(FDbgCounter);
  FDbgCounter := FDbgCounter + 1;
end;

procedure TPIRWriter.ResetFuncCounters;
begin
  FTmpCounter   := 0;
  FLabelCounter := 0;
end;

procedure TPIRWriter.SaveFuncCounters(out ATmp, ALbl: Int);
begin
  ATmp := FTmpCounter;
  ALbl := FLabelCounter;
end;

procedure TPIRWriter.RestoreFuncCounters(ATmp, ALbl: Int);
begin
  FTmpCounter   := ATmp;
  FLabelCounter := ALbl;
end;

procedure TPIRWriter.DeclareType(const AName, ADeclLine: string);
begin
  if FTypeNames.IndexOf(AName) >= 0 then Exit;
  FTypeNames.Add(AName);
  FTypes.Append(ADeclLine);
  FTypes.Append(#10);
end;

procedure TPIRWriter.DeclareSig(const AName, AParamsAndRet: string);
begin
  if FSigNames.IndexOf(AName) >= 0 then Exit;
  FSigNames.Add(AName);
  FSigs.Append('.sig ');
  FSigs.Append(PirSym(AName));
  FSigs.Append(' ');
  FSigs.Append(AParamsAndRet);
  FSigs.Append(#10);
end;

procedure TPIRWriter.DeclareExternFunc(const ASym, ASigLine: string);
var
  Key: string;
begin
  Key := RawSymName(ASym);
  if FExternNames.IndexOf(Key) >= 0 then Exit;
  FExternNames.Add(Key);
  FExterns.Append('.proc extern ');
  FExterns.Append(PirSym(Key));
  FExterns.Append(' ');
  FExterns.Append(ASigLine);
  FExterns.Append(#10);
end;

procedure TPIRWriter.DeclareExternGlobal(const ASym, ADeclLine: string);
var
  Key: string;
begin
  Key := RawSymName(ASym);
  if FExternNames.IndexOf(Key) >= 0 then Exit;
  FExternNames.Add(Key);
  FExterns.Append('.data extern ');
  FExterns.Append(PirSym(Key));
  if ADeclLine <> '' then
  begin
    FExterns.Append(', ');
    FExterns.Append(ADeclLine);
  end;
  FExterns.Append(#10);
end;

procedure TPIRWriter.DeclareDbg(const AId, ADeclLine: string);
begin
  if FDbgNames.IndexOf(AId) >= 0 then Exit;
  FDbgNames.Add(AId);
  FDbg.Append(ADeclLine);
  FDbg.Append(#10);
end;

function TPIRWriter.HasGlobal(const ASym: string): Boolean;
begin
  Result := FGlobalNames.IndexOf(RawSymName(ASym)) >= 0;
end;

procedure TPIRWriter.NoteGlobal(const ASym: string);
var
  Key: string;
begin
  Key := RawSymName(ASym);
  if FGlobalNames.IndexOf(Key) < 0 then
    FGlobalNames.Add(Key);
end;

procedure TPIRWriter.EmitGlobalLine(const ALine: string);
begin
  FGlobals.Append(ALine);
  FGlobals.Append(#10);
end;

procedure TPIRWriter.EmitFuncLine(const ALine: string);
begin
  FFuncs.Append(ALine);
  FFuncs.Append(#10);
end;

procedure TPIRWriter.EmitFuncRaw(const AText: string);
begin
  FFuncs.Append(AText);
end;

procedure TPIRWriter.EmitFuncBlank;
begin
  FFuncs.Append(#10);
end;

function TPIRWriter.InternBlaiseString(const AText: string): string;
var
  I, N: Int;
  Sym: string;
begin
  { Linear scan over exact string values (avoids TStringList Name=Value '='
    splitting hazards when strings contain '='). }
  for I := 0 to FStrMap.Count - 1 do
    if FStrMap.Strings[I] = AText then
      Exit('__str_' + IntToStr(I));

  Sym := '__str_' + IntToStr(FStrCounter);
  FStrCounter := FStrCounter + 1;
  FStrMap.Add(AText);
  N := Length(AText);
  { 24-byte Blaise immortal string header:
      [-24] Capacity:i64 = N
      [-16] pad:i32      = 0
      [-12] RefCount:i32 = -1 (immortal)
      [-8]  Length:i64   = N
      [0..] UTF-8 bytes + NUL }
  FStrLits.Append('.rodata @');
  FStrLits.Append(Sym);
  FStrLits.Append(', align 8'#10);
  FStrLits.Append('    .i64 ');
  FStrLits.Append(IntToStr(N));
  FStrLits.Append(#10'    .i32 0, -1'#10);
  FStrLits.Append('    .i64 ');
  FStrLits.Append(IntToStr(N));
  FStrLits.Append(#10);
  if N > 0 then
  begin
    FStrLits.Append('    .bytes "');
    FStrLits.Append(PirEscapeStr(AText));
    FStrLits.Append('"'#10);
  end;
  FStrLits.Append('    .i8 0'#10);
  FStrLits.Append('.enddata'#10);
  Result := Sym;
end;

function TPIRWriter.InternCString(const AText: string): string;
var
  I: Int;
  Sym: string;
begin
  for I := 0 to FCstrMap.Count - 1 do
    if FCstrMap.Strings[I] = AText then
      Exit('__cstr_' + IntToStr(I));

  Sym := '__cstr_' + IntToStr(FCStrCounter);
  FCStrCounter := FCStrCounter + 1;
  FCstrMap.Add(AText);
  FStrLits.Append('.rodata @');
  FStrLits.Append(Sym);
  FStrLits.Append(', align 1'#10);
  if Length(AText) > 0 then
  begin
    FStrLits.Append('    .bytes "');
    FStrLits.Append(PirEscapeStr(AText));
    FStrLits.Append('"'#10);
  end;
  FStrLits.Append('    .i8 0'#10);
  FStrLits.Append('.enddata'#10);
  Result := Sym;
end;

function TPIRWriter.BuildOutput: string;
var
  Res: TStringBuilder;
  I: Int;
begin
  Res := TStringBuilder.Create();
  try
    Res.Append('; Generated by blaise-pir (Blaise -> PIR v1.0.0 HIR)'#10);
    if FTargetTriple <> '' then
    begin
      Res.Append('.target "');
      Res.Append(FTargetTriple);
      Res.Append('"'#10);
    end;
    for I := 0 to FFiles.Count - 1 do
    begin
      Res.Append('.file ');
      Res.Append(IntToStr(I));
      Res.Append(', "');
      Res.Append(PirEscapeStr(FFiles.Strings[I]));
      Res.Append('"'#10);
    end;
    Res.Append(#10);

    if FTypes.Length > 0 then
    begin
      Res.Append(FTypes.ToString());
      Res.Append(#10);
    end;
    if FSigs.Length > 0 then
    begin
      Res.Append(FSigs.ToString());
      Res.Append(#10);
    end;
    if FExterns.Length > 0 then
    begin
      Res.Append(FExterns.ToString());
      Res.Append(#10);
    end;
    if FStrLits.Length > 0 then
    begin
      Res.Append(FStrLits.ToString());
      Res.Append(#10);
    end;
    if FGlobals.Length > 0 then
    begin
      Res.Append(FGlobals.ToString());
      Res.Append(#10);
    end;
    if FDbg.Length > 0 then
    begin
      Res.Append(FDbg.ToString());
      Res.Append(#10);
    end;
    if FFuncs.Length > 0 then
    begin
      Res.Append(FFuncs.ToString());
    end;
    Result := Res.ToString();
  finally
    Res.Free();
  end;
end;

end.
