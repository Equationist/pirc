{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit fpc_pir_writer;

{$mode objfpc}
{$H+}

{ Deterministic PIR v1.0.0 HIR text writer, symbol escaping, literal interning
  (AnsiString, ShortString, UnicodeString, C strings), and O(1) hash-deduped
  module-level registries (types, signatures, externs, globals, procedures). }

interface

uses
  SysUtils;

type
  TPirBuf = record
    Data: PAnsiChar;
    Len: SizeInt;
    Cap: SizeInt;
  end;

  TPirHashSlot = record
    Key: AnsiString;
    Val: AnsiString;
    Used: Boolean;
  end;

  TPirHashMap = record
    Slots: array of TPirHashSlot;
    Count: LongInt;
    Cap: LongInt;
  end;

  TPirWriter = class
  private
    FTargetTriple: AnsiString;
    FTypes: TPirBuf;
    FSigs: TPirBuf;
    FExterns: TPirBuf;
    FStrLits: TPirBuf;
    FGlobals: TPirBuf;
    FFuncs: TPirBuf;

    FTypeSet: TPirHashMap;
    FSigSet: TPirHashMap;
    FExternSet: TPirHashMap;
    FExternSyms: array of AnsiString;
    FExternLines: array of AnsiString;
    FExternCount: LongInt;
    FGlobalSet: TPirHashMap;
    FAnsiMap: TPirHashMap;
    FSstrMap: TPirHashMap;
    FCStrMap: TPirHashMap;

    FTmpCounter: LongInt;
    FLabelCounter: LongInt;
    FAnsiCounter: LongInt;
    FSstrCounter: LongInt;
    FCStrCounter: LongInt;
  public
    constructor Create;
    destructor Destroy; override;

    procedure Reset;
    procedure SetTargetTriple(const ATriple: AnsiString);
    function GetTargetTriple: AnsiString;

    function FreshTmp(const APrefix: AnsiString): AnsiString;
    function FreshLabel(const APrefix: AnsiString): AnsiString;
    procedure ResetFuncCounters;

    procedure DeclareType(const AName, ADeclLine: AnsiString);
    procedure DeclareSig(const AName, ASigBody: AnsiString);
    procedure DeclareExternFunc(const ASym, ADeclLine: AnsiString);
    procedure DeclareExternGlobal(const ASym, ADeclLine: AnsiString);

    function HasGlobal(const ASym: AnsiString): Boolean;
    procedure NoteGlobal(const ASym: AnsiString);
    procedure EmitGlobal(const ALine: AnsiString);
    procedure EmitFunc(const ALine: AnsiString);
    procedure EmitFuncRaw(const AText: AnsiString);
    procedure EmitFuncBlank;

    { Intern an immortal FPC AnsiString with 24-byte FpcStrHdr:
        [0] codepage:u16=65001, [2] elemsize:u16=1, [4] pad:i32=0,
        [8] refcnt:i64=-1, [16] len:i64, [24..] UTF-8 bytes + NUL.
      Returns the PIR global label WITHOUT leading '@' (data starts at +24). }
    function InternAnsiString(const AText: AnsiString): AnsiString;

    { Intern a ShortString constant: [0] len:u8, [1..len] bytes, NUL.
      Returns the PIR global label WITHOUT leading '@'. }
    function InternShortString(const AText: AnsiString): AnsiString;

    { Intern a NUL-terminated C string constant.
      Returns the PIR global label WITHOUT leading '@'. }
    function InternCString(const AText: AnsiString): AnsiString;

    function BuildOutput: AnsiString;
    function WriteToFile(const APath: AnsiString): Boolean;
  end;

procedure PirBufInit(var B: TPirBuf; InitCap: SizeInt);
procedure PirBufFree(var B: TPirBuf);
procedure PirBufClear(var B: TPirBuf);
procedure PirBufEnsure(var B: TPirBuf; Extra: SizeInt);
procedure PirBufPutRaw(var B: TPirBuf; P: PAnsiChar; N: SizeInt);
procedure PirBufPutStr(var B: TPirBuf; const S: AnsiString);
procedure PirBufPutLn(var B: TPirBuf; const S: AnsiString);
procedure PirBufPutInt(var B: TPirBuf; V: Int64);
function PirBufToStr(const B: TPirBuf): AnsiString;

procedure HashMapInit(var M: TPirHashMap; InitCap: LongInt);
procedure HashMapClear(var M: TPirHashMap);
function HashMapGet(const M: TPirHashMap; const Key: AnsiString; out Val: AnsiString): Boolean;
function HashMapHas(const M: TPirHashMap; const Key: AnsiString): Boolean;
procedure HashMapPut(var M: TPirHashMap; const Key, Val: AnsiString);

function PirSym(const AName: AnsiString): AnsiString;
function PirSanitizeName(const AName: AnsiString): AnsiString;
function PirEscapeBytes(const S: AnsiString): AnsiString;
function PirFormatFloat(V: Double): AnsiString;
function PirFormatFloat32(V: Single): AnsiString;
function PirCanonicalTriple(const ATriple: AnsiString): AnsiString;

implementation

procedure PirBufInit(var B: TPirBuf; InitCap: SizeInt);
begin
  if InitCap < 256 then InitCap := 256;
  B.Cap := InitCap;
  B.Len := 0;
  B.Data := PAnsiChar(GetMem(InitCap));
end;

procedure PirBufFree(var B: TPirBuf);
begin
  if B.Data <> nil then
  begin
    FreeMem(Pointer(B.Data));
    B.Data := nil;
  end;
  B.Len := 0;
  B.Cap := 0;
end;

procedure PirBufClear(var B: TPirBuf);
begin
  B.Len := 0;
end;

procedure PirBufEnsure(var B: TPirBuf; Extra: SizeInt);
var
  NewCap: SizeInt;
  P: Pointer;
begin
  if B.Data = nil then
  begin
    NewCap := 1024;
    if Extra + 1 > NewCap then NewCap := Extra + 1024;
    B.Data := PAnsiChar(GetMem(NewCap));
    B.Cap := NewCap;
    B.Len := 0;
    Exit;
  end;
  if B.Len + Extra + 1 <= B.Cap then Exit;
  NewCap := B.Cap * 2;
  while NewCap < B.Len + Extra + 1 do
    NewCap := NewCap * 2;
  P := Pointer(B.Data);
  ReallocMem(P, NewCap);
  B.Data := PAnsiChar(P);
  B.Cap := NewCap;
end;

procedure PirBufPutRaw(var B: TPirBuf; P: PAnsiChar; N: SizeInt);
begin
  if (N <= 0) or (P = nil) then Exit;
  PirBufEnsure(B, N);
  Move(P^, B.Data[B.Len], N);
  B.Len := B.Len + N;
end;

procedure PirBufPutStr(var B: TPirBuf; const S: AnsiString);
var
  N: SizeInt;
begin
  N := Length(S);
  if N <= 0 then Exit;
  PirBufPutRaw(B, PAnsiChar(S), N);
end;

procedure PirBufPutLn(var B: TPirBuf; const S: AnsiString);
var
  NL: AnsiChar;
begin
  PirBufPutStr(B, S);
  NL := #10;
  PirBufPutRaw(B, @NL, 1);
end;

procedure PirBufPutInt(var B: TPirBuf; V: Int64);
begin
  PirBufPutStr(B, IntToStr(V));
end;

function PirBufToStr(const B: TPirBuf): AnsiString;
begin
  Result := '';
  if (B.Len <= 0) or (B.Data = nil) then Exit;
  SetLength(Result, B.Len);
  Move(B.Data^, PAnsiChar(Result)^, B.Len);
end;

{ ---- Simple open-addressed string hash map ---- }

function HashStr(const S: AnsiString): QWord;
var
  I, N: SizeInt;
  H: QWord;
begin
  H := QWord($CBF29CE484222325);
  N := Length(S);
  for I := 1 to N do
  begin
    H := H xor QWord(Byte(S[I]));
    H := H * QWord(1099511628211);
  end;
  Result := H;
end;

procedure HashMapInit(var M: TPirHashMap; InitCap: LongInt);
begin
  if InitCap < 32 then InitCap := 32;
  SetLength(M.Slots, InitCap);
  M.Count := 0;
  M.Cap := InitCap;
end;

procedure HashMapClear(var M: TPirHashMap);
var
  I: LongInt;
begin
  for I := 0 to M.Cap - 1 do
  begin
    M.Slots[I].Used := False;
    M.Slots[I].Key := '';
    M.Slots[I].Val := '';
  end;
  M.Count := 0;
end;

procedure HashMapGrow(var M: TPirHashMap);
var
  OldSlots: array of TPirHashSlot;
  OldCap, NewCap, I: LongInt;
  Idx, Mask: QWord;
begin
  OldSlots := M.Slots;
  OldCap := M.Cap;
  NewCap := OldCap * 2;
  if NewCap < 64 then NewCap := 64;
  M.Slots := nil;
  SetLength(M.Slots, NewCap);
  M.Cap := NewCap;
  M.Count := 0;
  Mask := QWord(NewCap - 1);
  for I := 0 to OldCap - 1 do
  begin
    if OldSlots[I].Used then
    begin
      Idx := HashStr(OldSlots[I].Key) and Mask;
      while M.Slots[LongInt(Idx)].Used do
        Idx := (Idx + 1) and Mask;
      M.Slots[LongInt(Idx)].Key := OldSlots[I].Key;
      M.Slots[LongInt(Idx)].Val := OldSlots[I].Val;
      M.Slots[LongInt(Idx)].Used := True;
      M.Count := M.Count + 1;
    end;
  end;
end;

function HashMapGet(const M: TPirHashMap; const Key: AnsiString; out Val: AnsiString): Boolean;
var
  Idx, Mask: QWord;
begin
  Val := '';
  if M.Cap <= 0 then Exit(False);
  Mask := QWord(M.Cap - 1);
  Idx := HashStr(Key) and Mask;
  while M.Slots[LongInt(Idx)].Used do
  begin
    if M.Slots[LongInt(Idx)].Key = Key then
    begin
      Val := M.Slots[LongInt(Idx)].Val;
      Exit(True);
    end;
    Idx := (Idx + 1) and Mask;
  end;
  Result := False;
end;

function HashMapHas(const M: TPirHashMap; const Key: AnsiString): Boolean;
var
  Dummy: AnsiString;
begin
  Result := HashMapGet(M, Key, Dummy);
end;

procedure HashMapPut(var M: TPirHashMap; const Key, Val: AnsiString);
var
  Idx, Mask: QWord;
begin
  if (M.Cap <= 0) or ((M.Count + 1) * 10 >= M.Cap * 7) then
    HashMapGrow(M);
  Mask := QWord(M.Cap - 1);
  Idx := HashStr(Key) and Mask;
  while M.Slots[LongInt(Idx)].Used do
  begin
    if M.Slots[LongInt(Idx)].Key = Key then
    begin
      M.Slots[LongInt(Idx)].Val := Val;
      Exit;
    end;
    Idx := (Idx + 1) and Mask;
  end;
  M.Slots[LongInt(Idx)].Key := Key;
  M.Slots[LongInt(Idx)].Val := Val;
  M.Slots[LongInt(Idx)].Used := True;
  M.Count := M.Count + 1;
end;

{ ---- Symbol & formatting helpers ---- }

function IsPirIdentStart(B: Byte): Boolean;
begin
  Result := ((B >= Ord('A')) and (B <= Ord('Z')))
         or ((B >= Ord('a')) and (B <= Ord('z')))
         or (B = Ord('_'));
end;

function IsPirIdentChar(B: Byte): Boolean;
begin
  Result := IsPirIdentStart(B) or ((B >= Ord('0')) and (B <= Ord('9')));
end;

function PirSanitizeName(const AName: AnsiString): AnsiString;
var
  I, N: SizeInt;
  B: Byte;
begin
  N := Length(AName);
  if N = 0 then Exit('__anon');
  SetLength(Result, N);
  for I := 1 to N do
  begin
    B := Byte(AName[I]);
    if IsPirIdentChar(B) then
      Result[I] := AnsiChar(B)
    else
      Result[I] := '_';
  end;
  if not IsPirIdentStart(Byte(Result[1])) then
    Result := '_' + Result;
end;

function PirSym(const AName: AnsiString): AnsiString;
var
  I, N: SizeInt;
  Simple: Boolean;
begin
  N := Length(AName);
  if N = 0 then Exit('@__anon');
  Simple := IsPirIdentStart(Byte(AName[1]));
  if Simple then
  begin
    for I := 2 to N do
    begin
      if not IsPirIdentChar(Byte(AName[I])) then
      begin
        Simple := False;
        Break;
      end;
    end;
  end;
  if Simple then
    Result := '@' + AName
  else
    Result := '@"' + PirEscapeBytes(AName) + '"';
end;

function PirEscapeBytes(const S: AnsiString): AnsiString;
const
  HexChars: AnsiString = '0123456789abcdef';
var
  Buf: TPirBuf;
  I, N: SizeInt;
  B: Byte;
  Esc: AnsiString;
begin
  N := Length(S);
  if N = 0 then Exit('');
  PirBufInit(Buf, N * 2 + 16);
  for I := 1 to N do
  begin
    B := Byte(S[I]);
    if B = Ord('\') then PirBufPutStr(Buf, '\\')
    else if B = Ord('"') then PirBufPutStr(Buf, '\"')
    else if B = 10 then PirBufPutStr(Buf, '\n')
    else if B = 13 then PirBufPutStr(Buf, '\r')
    else if B = 9 then PirBufPutStr(Buf, '\t')
    else if (B >= 32) and (B <= 126) then
      PirBufPutRaw(Buf, @S[I], 1)
    else
    begin
      Esc := '\x' + HexChars[(B shr 4) + 1] + HexChars[(B and 15) + 1];
      PirBufPutStr(Buf, Esc);
    end;
  end;
  Result := PirBufToStr(Buf);
  PirBufFree(Buf);
end;

function PirFormatFloat(V: Double): AnsiString;
var
  Bits: QWord;
begin
  Bits := 0;
  Move(V, Bits, 8);
  Result := 'f64:0x' + IntToHex(Bits, 16);
end;

function PirFormatFloat32(V: Single): AnsiString;
var
  Bits: DWord;
begin
  Bits := 0;
  Move(V, Bits, 4);
  Result := 'f32:0x' + IntToHex(QWord(Bits), 8);
end;

function PirCanonicalTriple(const ATriple: AnsiString): AnsiString;
var
  L: AnsiString;
begin
  L := LowerCase(Trim(ATriple));
  if (L = '') or (L = 'host') then
    Exit('');
  if (L = 'darwin-arm64') or (L = 'arm64-darwin') then
    Exit('aarch64-apple-darwin');
  if (L = 'x86_64-darwin') or (L = 'darwin-x86_64') then
    Exit('x86_64-apple-darwin');
  if (L = 'linux-x86_64') or (L = 'x86_64-linux') then
    Exit('x86_64-unknown-linux-gnu');
  if (L = 'linux-aarch64') or (L = 'aarch64-linux') then
    Exit('aarch64-unknown-linux-gnu');
  if (L = 'riscv64-linux') or (L = 'linux-riscv64') then
    Exit('riscv64-unknown-linux-gnu');
  Result := ATriple;
end;

{ ---- TPirWriter ---- }

constructor TPirWriter.Create;
begin
  inherited Create;
  FTargetTriple := '';
  PirBufInit(FTypes, 4096);
  PirBufInit(FSigs, 4096);
  PirBufInit(FExterns, 8192);
  PirBufInit(FStrLits, 16384);
  PirBufInit(FGlobals, 16384);
  PirBufInit(FFuncs, 65536);
  HashMapInit(FTypeSet, 64);
  HashMapInit(FSigSet, 64);
  HashMapInit(FExternSet, 128);
  HashMapInit(FGlobalSet, 256);
  HashMapInit(FAnsiMap, 256);
  HashMapInit(FSstrMap, 256);
  HashMapInit(FCStrMap, 128);
  FTmpCounter := 0;
  FLabelCounter := 0;
  FAnsiCounter := 0;
  FSstrCounter := 0;
  FCStrCounter := 0;
  FExternCount := 0;
end;

destructor TPirWriter.Destroy;
begin
  PirBufFree(FTypes);
  PirBufFree(FSigs);
  PirBufFree(FExterns);
  PirBufFree(FStrLits);
  PirBufFree(FGlobals);
  PirBufFree(FFuncs);
  inherited Destroy;
end;

procedure TPirWriter.Reset;
begin
  PirBufClear(FTypes);
  PirBufClear(FSigs);
  PirBufClear(FExterns);
  PirBufClear(FStrLits);
  PirBufClear(FGlobals);
  PirBufClear(FFuncs);
  HashMapClear(FTypeSet);
  HashMapClear(FSigSet);
  HashMapClear(FExternSet);
  HashMapClear(FGlobalSet);
  HashMapClear(FAnsiMap);
  HashMapClear(FSstrMap);
  HashMapClear(FCStrMap);
  FTmpCounter := 0;
  FLabelCounter := 0;
  FAnsiCounter := 0;
  FSstrCounter := 0;
  FCStrCounter := 0;
  FExternCount := 0;
  SetLength(FExternSyms, 0);
  SetLength(FExternLines, 0);
end;

procedure TPirWriter.SetTargetTriple(const ATriple: AnsiString);
begin
  FTargetTriple := PirCanonicalTriple(ATriple);
end;

function TPirWriter.GetTargetTriple: AnsiString;
begin
  Result := FTargetTriple;
end;

function TPirWriter.FreshTmp(const APrefix: AnsiString): AnsiString;
begin
  Result := '%' + APrefix + '_' + IntToStr(FTmpCounter);
  FTmpCounter := FTmpCounter + 1;
end;

function TPirWriter.FreshLabel(const APrefix: AnsiString): AnsiString;
begin
  Result := APrefix + IntToStr(FLabelCounter);
  FLabelCounter := FLabelCounter + 1;
end;

procedure TPirWriter.ResetFuncCounters;
begin
  FTmpCounter := 0;
  FLabelCounter := 0;
end;

procedure TPirWriter.DeclareType(const AName, ADeclLine: AnsiString);
begin
  if HashMapHas(FTypeSet, AName) then Exit;
  HashMapPut(FTypeSet, AName, '1');
  PirBufPutLn(FTypes, ADeclLine);
end;

procedure TPirWriter.DeclareSig(const AName, ASigBody: AnsiString);
begin
  if HashMapHas(FSigSet, AName) then Exit;
  HashMapPut(FSigSet, AName, '1');
  PirBufPutLn(FSigs, '.sig ' + PirSym(AName) + ' ' + ASigBody);
end;

procedure TPirWriter.DeclareExternFunc(const ASym, ADeclLine: AnsiString);
var
  NewCap, Idx: LongInt;
  Existing: AnsiString;
begin
  if HashMapGet(FExternSet, ASym, Existing) then
  begin
    Idx := StrToIntDef(Existing, -1);
    if (Idx >= 0) and (Idx < FExternCount) and
       ((Copy(FExternLines[Idx], 1, 5) = '.data') or (Copy(FExternLines[Idx], 1, 7) = '.rodata')) then
      FExternLines[Idx] := ADeclLine;
    Exit;
  end;
  HashMapPut(FExternSet, ASym, IntToStr(FExternCount));
  if FExternCount >= Length(FExternSyms) then
  begin
    NewCap := Length(FExternSyms) * 2;
    if NewCap < 64 then NewCap := 64;
    SetLength(FExternSyms, NewCap);
    SetLength(FExternLines, NewCap);
  end;
  FExternSyms[FExternCount] := ASym;
  FExternLines[FExternCount] := ADeclLine;
  FExternCount := FExternCount + 1;
end;

procedure TPirWriter.DeclareExternGlobal(const ASym, ADeclLine: AnsiString);
var
  NewCap: LongInt;
begin
  if HashMapHas(FExternSet, ASym) then Exit;
  HashMapPut(FExternSet, ASym, IntToStr(FExternCount));
  if FExternCount >= Length(FExternSyms) then
  begin
    NewCap := Length(FExternSyms) * 2;
    if NewCap < 64 then NewCap := 64;
    SetLength(FExternSyms, NewCap);
    SetLength(FExternLines, NewCap);
  end;
  FExternSyms[FExternCount] := ASym;
  FExternLines[FExternCount] := ADeclLine;
  FExternCount := FExternCount + 1;
end;

function TPirWriter.HasGlobal(const ASym: AnsiString): Boolean;
begin
  Result := HashMapHas(FGlobalSet, ASym);
end;

procedure TPirWriter.NoteGlobal(const ASym: AnsiString);
begin
  if not HashMapHas(FGlobalSet, ASym) then
    HashMapPut(FGlobalSet, ASym, '1');
end;

procedure TPirWriter.EmitGlobal(const ALine: AnsiString);
begin
  PirBufPutLn(FGlobals, ALine);
end;

procedure TPirWriter.EmitFunc(const ALine: AnsiString);
begin
  PirBufPutLn(FFuncs, ALine);
end;

procedure TPirWriter.EmitFuncRaw(const AText: AnsiString);
begin
  PirBufPutStr(FFuncs, AText);
end;

procedure TPirWriter.EmitFuncBlank;
begin
  PirBufPutLn(FFuncs, '');
end;

function TPirWriter.InternAnsiString(const AText: AnsiString): AnsiString;
var
  Sym: AnsiString;
begin
  if HashMapGet(FAnsiMap, AText, Sym) then Exit(Sym);
  Sym := '__fpc_astr_' + IntToStr(FAnsiCounter);
  FAnsiCounter := FAnsiCounter + 1;
  HashMapPut(FAnsiMap, AText, Sym);
  { 24-byte FpcStrHdr:
      [0]  codepage:u16 = 65001
      [2]  elemsize:u16 = 1
      [4]  pad:i32      = 0
      [8]  refcnt:i64   = -1 (immortal)
      [16] len:i64      = Length(AText)
      [24..] bytes + NUL }
  PirBufPutLn(FStrLits, '.rodata @' + Sym + ', align 8');
  PirBufPutLn(FStrLits, '    .i16 65001');
  PirBufPutLn(FStrLits, '    .i16 1');
  PirBufPutLn(FStrLits, '    .i32 0');
  PirBufPutLn(FStrLits, '    .i64 -1');
  PirBufPutLn(FStrLits, '    .i64 ' + IntToStr(Int64(Length(AText))));
  if Length(AText) > 0 then
    PirBufPutLn(FStrLits, '    .bytes "' + PirEscapeBytes(AText) + '"');
  PirBufPutLn(FStrLits, '    .i8 0');
  PirBufPutLn(FStrLits, '.enddata');
  Result := Sym;
end;

function TPirWriter.InternShortString(const AText: AnsiString): AnsiString;
var
  S, Sym: AnsiString;
  N: LongInt;
begin
  S := AText;
  if Length(S) > 255 then S := Copy(S, 1, 255);
  if HashMapGet(FSstrMap, S, Sym) then Exit(Sym);
  Sym := '__fpc_sstr_' + IntToStr(FSstrCounter);
  FSstrCounter := FSstrCounter + 1;
  HashMapPut(FSstrMap, S, Sym);
  N := Length(S);
  PirBufPutLn(FStrLits, '.rodata @' + Sym + ', align 1');
  PirBufPutLn(FStrLits, '    .i8 ' + IntToStr(N));
  if N > 0 then
    PirBufPutLn(FStrLits, '    .bytes "' + PirEscapeBytes(S) + '"');
  PirBufPutLn(FStrLits, '    .i8 0');
  PirBufPutLn(FStrLits, '.enddata');
  Result := Sym;
end;

function TPirWriter.InternCString(const AText: AnsiString): AnsiString;
var
  Sym: AnsiString;
begin
  if HashMapGet(FCStrMap, AText, Sym) then Exit(Sym);
  Sym := '__fpc_cstr_' + IntToStr(FCStrCounter);
  FCStrCounter := FCStrCounter + 1;
  HashMapPut(FCStrMap, AText, Sym);
  PirBufPutLn(FStrLits, '.rodata @' + Sym + ', align 1');
  if Length(AText) > 0 then
    PirBufPutLn(FStrLits, '    .bytes "' + PirEscapeBytes(AText) + '"');
  PirBufPutLn(FStrLits, '    .i8 0');
  PirBufPutLn(FStrLits, '.enddata');
  Result := Sym;
end;

function TPirWriter.BuildOutput: AnsiString;
var
  OutBuf: TPirBuf;
  Total: SizeInt;
  I: LongInt;
begin
  Total := FTypes.Len + FSigs.Len + FStrLits.Len + FGlobals.Len + FFuncs.Len + SizeInt(FExternCount) * 80 + 512;
  PirBufInit(OutBuf, Total);
  PirBufPutLn(OutBuf, '; Generated by fpc-pir (FreePascal 3.2.4 -> PIR v1.0.0 HIR)');
  PirBufPutLn(OutBuf, '.target "' + FTargetTriple + '"');
  PirBufPutLn(OutBuf, '');
  if FTypes.Len > 0 then
  begin
    PirBufPutRaw(OutBuf, FTypes.Data, FTypes.Len);
    PirBufPutLn(OutBuf, '');
  end;
  if FSigs.Len > 0 then
  begin
    PirBufPutRaw(OutBuf, FSigs.Data, FSigs.Len);
    PirBufPutLn(OutBuf, '');
  end;
  if FExternCount > 0 then
  begin
    for I := 0 to FExternCount - 1 do
    begin
      if (not HashMapHas(FGlobalSet, FExternSyms[I])) and
         (not HashMapHas(FGlobalSet, '__defproc_' + FExternSyms[I])) then
        PirBufPutLn(OutBuf, FExternLines[I]);
    end;
    PirBufPutLn(OutBuf, '');
  end;
  if FStrLits.Len > 0 then
  begin
    PirBufPutRaw(OutBuf, FStrLits.Data, FStrLits.Len);
    PirBufPutLn(OutBuf, '');
  end;
  if FGlobals.Len > 0 then
  begin
    PirBufPutRaw(OutBuf, FGlobals.Data, FGlobals.Len);
    PirBufPutLn(OutBuf, '');
  end;
  if FFuncs.Len > 0 then
    PirBufPutRaw(OutBuf, FFuncs.Data, FFuncs.Len);
  Result := PirBufToStr(OutBuf);
  PirBufFree(OutBuf);
end;

function TPirWriter.WriteToFile(const APath: AnsiString): Boolean;
var
  F: File;
  OutStr: AnsiString;
begin
  Result := False;
  OutStr := BuildOutput;
  Assign(F, APath);
  Rewrite(F, 1);
  if IOResult <> 0 then Exit(False);
  if Length(OutStr) > 0 then
    BlockWrite(F, PAnsiChar(OutStr)^, Length(OutStr));
  Close(F);
  Result := True;
end;

end.
