{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit Strings;

{$mode objfpc}
{$H-}

interface

function StrLen(p: PAnsiChar): SizeInt;
function StrCopy(dest, src: PAnsiChar): PAnsiChar;
function StrPCopy(dest: PAnsiChar; const src: AnsiString): PAnsiChar;
function StrPas(p: PAnsiChar): ShortString;
function StrComp(s1, s2: PAnsiChar): LongInt;
function StrIComp(s1, s2: PAnsiChar): LongInt;
function StrNew(p: PAnsiChar): PAnsiChar;
procedure StrDispose(p: PAnsiChar);
function StrScan(p: PAnsiChar; c: AnsiChar): PAnsiChar;
function StrRScan(p: PAnsiChar; c: AnsiChar): PAnsiChar;
function StrPos(s1, s2: PAnsiChar): PAnsiChar;
function StrEnd(p: PAnsiChar): PAnsiChar;
function StrCat(dest, src: PAnsiChar): PAnsiChar;
function StrLCopy(dest, src: PAnsiChar; maxLen: SizeInt): PAnsiChar;
function StrLComp(s1, s2: PAnsiChar; l: SizeInt): LongInt;

implementation

function c_strlen(s: PAnsiChar): Int64; cdecl; external 'c' name 'strlen';
function c_strcpy(d, s: PAnsiChar): PAnsiChar; cdecl; external 'c' name 'strcpy';
function c_strcmp(a, b: PAnsiChar): LongInt; cdecl; external 'c' name 'strcmp';
function c_malloc(n: Int64): Pointer; cdecl; external 'c' name 'malloc';
procedure c_free(p: Pointer); cdecl; external 'c' name 'free';

function StrLen(p: PAnsiChar): SizeInt;
begin
  if p = nil then Exit(0);
  Result := c_strlen(p);
end;

function StrCopy(dest, src: PAnsiChar): PAnsiChar;
begin
  Result := c_strcpy(dest, src);
end;

function StrPCopy(dest: PAnsiChar; const src: AnsiString): PAnsiChar;
begin
  Result := c_strcpy(dest, PAnsiChar(src));
end;

function StrPas(p: PAnsiChar): ShortString;
var
  i, n: SizeInt;
begin
  Result := '';
  if p = nil then Exit;
  n := c_strlen(p);
  if n > 255 then n := 255;
  SetLength(Result, n);
  for i := 1 to n do
    Result[i] := p[i - 1];
end;

function StrComp(s1, s2: PAnsiChar): LongInt;
begin
  Result := c_strcmp(s1, s2);
end;

function StrIComp(s1, s2: PAnsiChar): LongInt;
var
  i: SizeInt;
  c1, c2: Byte;
begin
  i := 0;
  while True do
  begin
    c1 := Byte(s1[i]);
    c2 := Byte(s2[i]);
    if (c1 >= 65) and (c1 <= 90) then c1 := c1 + 32;
    if (c2 >= 65) and (c2 <= 90) then c2 := c2 + 32;
    if c1 <> c2 then Exit(LongInt(c1) - LongInt(c2));
    if c1 = 0 then Exit(0);
    i := i + 1;
  end;
end;

function StrNew(p: PAnsiChar): PAnsiChar;
var
  n: SizeInt;
begin
  if (p = nil) or (p[0] = #0) then Exit(nil);
  n := c_strlen(p);
  Result := PAnsiChar(c_malloc(n + 1));
  c_strcpy(Result, p);
end;

procedure StrDispose(p: PAnsiChar);
begin
  if p <> nil then c_free(Pointer(p));
end;

function StrScan(p: PAnsiChar; c: AnsiChar): PAnsiChar;
var i: SizeInt;
begin
  if p = nil then Exit(nil);
  i := 0;
  while True do
  begin
    if p[i] = c then Exit(@p[i]);
    if p[i] = #0 then Exit(nil);
    i := i + 1;
  end;
end;

function StrRScan(p: PAnsiChar; c: AnsiChar): PAnsiChar;
var i: SizeInt;
begin
  Result := nil;
  if p = nil then Exit;
  i := 0;
  while True do
  begin
    if p[i] = c then Result := @p[i];
    if p[i] = #0 then Exit;
    i := i + 1;
  end;
end;

function StrPos(s1, s2: PAnsiChar): PAnsiChar;
var i, j, l1, l2: SizeInt; ok: Boolean;
begin
  if (s1 = nil) or (s2 = nil) then Exit(nil);
  l1 := c_strlen(s1); l2 := c_strlen(s2);
  if l2 = 0 then Exit(s1);
  if l2 > l1 then Exit(nil);
  for i := 0 to l1 - l2 do
  begin
    ok := True;
    for j := 0 to l2 - 1 do
      if s1[i + j] <> s2[j] then begin ok := False; Break; end;
    if ok then Exit(@s1[i]);
  end;
  Result := nil;
end;

function StrEnd(p: PAnsiChar): PAnsiChar;
begin
  if p = nil then Exit(nil);
  Result := @p[c_strlen(p)];
end;

function StrCat(dest, src: PAnsiChar): PAnsiChar;
begin
  c_strcpy(StrEnd(dest), src);
  Result := dest;
end;

function StrLCopy(dest, src: PAnsiChar; maxLen: SizeInt): PAnsiChar;
var i: SizeInt;
begin
  i := 0;
  while (i < maxLen) and (src[i] <> #0) do
  begin
    dest[i] := src[i];
    i := i + 1;
  end;
  dest[i] := #0;
  Result := dest;
end;

function StrLComp(s1, s2: PAnsiChar; l: SizeInt): LongInt;
var i: SizeInt;
begin
  i := 0;
  while i < l do
  begin
    if s1[i] <> s2[i] then Exit(LongInt(Byte(s1[i])) - LongInt(Byte(s2[i])));
    if s1[i] = #0 then Exit(0);
    i := i + 1;
  end;
  Result := 0;
end;

end.
