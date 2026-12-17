{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit charset;

{$mode objfpc}
{$H-}

interface

type
  tunicodechar = word;
  tunicodestring = ^tunicodechar;
  tunicodecharmappingflag = (umf_noinfo, umf_leadbyte, umf_undefined, umf_unused);
  punicodecharmapping = ^tunicodecharmapping;
  tunicodecharmapping = packed record
    unicode: tunicodechar;
    flag: tunicodecharmappingflag;
    reserved: byte;
  end;
  preversecharmapping = ^treversecharmapping;
  treversecharmapping = packed record
    unicode: tunicodechar;
    char1: byte;
    char2: byte;
  end;
  punicodemap = ^tunicodemap;
  tunicodemap = record
    cpname: string[20];
    cp: word;
    map: punicodecharmapping;
    lastchar: longint;
    reversemap: preversecharmapping;
    reversemaplength: longint;
    next: punicodemap;
    internalmap: boolean;
  end;

function loadunicodemapping(const cpname, f: string; cp: word): punicodemap;
procedure registermapping(p: punicodemap);
function registerbinarymapping(const directory, cpname: string): boolean;
function getmap(const s: string): punicodemap; overload;
function getmap(cp: word): punicodemap; overload;
function mappingavailable(const s: string): boolean; overload;
function mappingavailable(cp: word): boolean; overload;
function getunicode(c: char; p: punicodemap): tunicodechar;
function getascii(c: tunicodechar; p: punicodemap): string;

implementation

function loadunicodemapping(const cpname, f: string; cp: word): punicodemap;
begin
  Result := nil;
end;

procedure registermapping(p: punicodemap);
begin
end;

function registerbinarymapping(const directory, cpname: string): boolean;
begin
  Result := False;
end;

function getmap(const s: string): punicodemap;
begin
  Result := nil;
end;

function getmap(cp: word): punicodemap;
begin
  Result := nil;
end;

function mappingavailable(const s: string): boolean;
begin
  Result := (s = 'utf8') or (s = 'utf-8') or (s = 'ascii') or (s = 'us-ascii');
end;

function mappingavailable(cp: word): boolean;
begin
  Result := (cp = 65001) or (cp = 20127) or (cp = 0);
end;

function getunicode(c: char; p: punicodemap): tunicodechar;
begin
  Result := Word(Ord(c));
end;

function getascii(c: tunicodechar; p: punicodemap): string;
begin
  if c < 128 then Result := Chr(Byte(c))
  else Result := '?';
end;

end.
