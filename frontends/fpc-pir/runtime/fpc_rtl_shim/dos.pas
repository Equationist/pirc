{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit Dos;

{$mode objfpc}
{$H-}

interface

const
  ReadOnly  = $01;
  Hidden    = $02;
  SysFile   = $04;
  VolumeID  = $08;
  Directory = $10;
  Archive   = $20;
  AnyFile   = $3F;

type
  PathStr = ShortString;
  DirStr  = ShortString;
  NameStr = ShortString;
  ExtStr  = ShortString;

  DateTime = record
    Year, Month, Day, Hour, Min, Sec: Word;
  end;

  SearchRec = record
    Fill: array[1..21] of Byte;
    Attr: Byte;
    Time: LongInt;
    Size: Int64;
    Name: ShortString;
  end;

var
  DosError: Integer;

function GetEnv(const envvar: ShortString): ShortString;
procedure GetTime(var Hour, Minute, Second, Sec100: Word);
procedure GetDate(var Year, Month, Day, DayOfWeek: Word);
function FExpand(const path: PathStr): PathStr;
procedure FSplit(const path: PathStr; var dir: DirStr; var name: NameStr; var ext: ExtStr);
function FSearch(const path: PathStr; const dirlist: ShortString): PathStr;
procedure UnpackTime(p: LongInt; var t: DateTime);
procedure PackTime(var t: DateTime; var p: LongInt);

implementation

function rt_getenv_cstr(name: PAnsiChar): PAnsiChar; cdecl; external 'c' name 'fpc_pir_getenv_cstr';
function rt_expand_filename(path: PAnsiChar): AnsiString; cdecl; external 'c' name 'fpc_pir_expand_filename';
function rt_file_exists(path: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_file_exists';
procedure rt_get_local_time(var y, m, d, hh, mm, ss, ms: Word); cdecl; external 'c' name 'fpc_pir_get_local_time';

function GetEnv(const envvar: ShortString): ShortString;
var
  p: PAnsiChar;
  s: AnsiString;
begin
  s := envvar;
  p := rt_getenv_cstr(PAnsiChar(s));
  if p = nil then Result := ''
  else Result := AnsiString(p);
end;

procedure GetTime(var Hour, Minute, Second, Sec100: Word);
var
  y, m, d, ms: Word;
begin
  rt_get_local_time(y, m, d, Hour, Minute, Second, ms);
  Sec100 := ms div 10;
end;

procedure GetDate(var Year, Month, Day, DayOfWeek: Word);
var
  hh, mm, ss, ms: Word;
begin
  rt_get_local_time(Year, Month, Day, hh, mm, ss, ms);
  DayOfWeek := 0;
end;

function FExpand(const path: PathStr): PathStr;
var
  s: AnsiString;
begin
  s := path;
  Result := rt_expand_filename(PAnsiChar(s));
end;

procedure FSplit(const path: PathStr; var dir: DirStr; var name: NameStr; var ext: ExtStr);
var
  i, slashPos, dotPos, n: Integer;
begin
  n := Length(path);
  slashPos := 0;
  dotPos := 0;
  for i := n downto 1 do
  begin
    if (path[i] = '/') or (path[i] = '\') then
    begin
      slashPos := i;
      Break;
    end;
    if (dotPos = 0) and (path[i] = '.') then
      dotPos := i;
  end;
  if slashPos > 0 then dir := Copy(path, 1, slashPos) else dir := '';
  if dotPos > slashPos then
  begin
    name := Copy(path, slashPos + 1, dotPos - slashPos - 1);
    ext := Copy(path, dotPos, n - dotPos + 1);
  end
  else
  begin
    name := Copy(path, slashPos + 1, n - slashPos);
    ext := '';
  end;
end;

function FSearch(const path: PathStr; const dirlist: ShortString): PathStr;
var
  s: AnsiString;
begin
  s := path;
  if rt_file_exists(PAnsiChar(s)) <> 0 then
    Exit(path);
  Result := '';
end;

procedure UnpackTime(p: LongInt; var t: DateTime);
begin
  t.Year := 2026; t.Month := 1; t.Day := 1;
  t.Hour := 0; t.Min := 0; t.Sec := 0;
end;

procedure PackTime(var t: DateTime; var p: LongInt);
begin
  p := 0;
end;

end.
