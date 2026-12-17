{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit Unix;

{$mode objfpc}
{$H-}

interface

uses BaseUnix;

function fpSystem(const command: RawByteString): cint;
function Shell(const command: RawByteString): cint;
procedure POpen(var f: Text; const prog: AnsiString; rw: Char); overload;
procedure POpen(var f: File; const prog: AnsiString; rw: Char); overload;
function PClose(var f: Text): LongInt; overload;
function PClose(var f: File): LongInt; overload;

implementation

function rt_system(cmd: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_system';

function fpSystem(const command: RawByteString): cint;
begin
  Result := rt_system(PAnsiChar(command));
end;

function Shell(const command: RawByteString): cint;
begin
  Result := rt_system(PAnsiChar(command));
end;

procedure POpen(var f: Text; const prog: AnsiString; rw: Char);
begin
end;

procedure POpen(var f: File; const prog: AnsiString; rw: Char);
begin
end;

function PClose(var f: Text): LongInt;
begin
  Result := 0;
end;

function PClose(var f: File): LongInt;
begin
  Result := 0;
end;

end.
