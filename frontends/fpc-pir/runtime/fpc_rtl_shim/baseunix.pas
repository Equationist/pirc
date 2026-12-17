{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit BaseUnix;

{$mode objfpc}
{$H-}

interface

const
  SIGINT  = 2;
  SIGTERM = 15;
  SIG_DFL = Pointer(0);
  SIG_IGN = Pointer(1);
  F_OK    = 0;
  X_OK    = 1;
  W_OK    = 2;
  R_OK    = 4;
  S_IFMT  = $F000;
  S_IFDIR = $4000;
  S_IFREG = $8000;

type
  cint = LongInt;
  cuint = LongWord;
  clong = Int64;
  culong = QWord;
  size_t = QWord;
  ssize_t = Int64;
  mode_t = LongWord;
  pid_t = LongInt;
  SignalHandler = procedure(sig: cint); cdecl;
  TSignalHandler = SignalHandler;

  TStat = record
    st_mode: mode_t;
    st_size: Int64;
    st_mtime: Int64;
  end;
  Stat = TStat;

function fpGetEnv(name: PAnsiChar): PAnsiChar;
function fpChmod(const path: RawByteString; mode: mode_t): cint;
function fpUnlink(const path: RawByteString): cint;
function fpGetPID: pid_t;
function fpSignal(sig: cint; handler: SignalHandler): SignalHandler;
function fpStat(const path: RawByteString; var info: TStat): cint;
function fpAccess(const path: RawByteString; mode: cint): cint;
function fpS_ISDIR(m: mode_t): Boolean;
function fpS_ISREG(m: mode_t): Boolean;

implementation

function rt_getenv_cstr(name: PAnsiChar): PAnsiChar; cdecl; external 'c' name 'fpc_pir_getenv_cstr';
function rt_chmod(path: PAnsiChar; mode: LongInt): LongInt; cdecl; external 'c' name 'fpc_pir_chmod';
function rt_delete_file(path: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_delete_file';
function rt_getpid: Int64; cdecl; external 'c' name 'fpc_pir_getpid';
function rt_file_exists(path: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_file_exists';
function rt_dir_exists(path: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_dir_exists';
function rt_file_age(path: PAnsiChar): Int64; cdecl; external 'c' name 'fpc_pir_file_age';

function fpGetEnv(name: PAnsiChar): PAnsiChar;
begin
  Result := rt_getenv_cstr(name);
end;

function fpChmod(const path: RawByteString; mode: mode_t): cint;
begin
  Result := rt_chmod(PAnsiChar(path), LongInt(mode));
end;

function fpUnlink(const path: RawByteString): cint;
begin
  if rt_delete_file(PAnsiChar(path)) <> 0 then Result := 0 else Result := -1;
end;

function fpGetPID: pid_t;
begin
  Result := pid_t(rt_getpid());
end;

function fpSignal(sig: cint; handler: SignalHandler): SignalHandler;
begin
  Result := nil;
end;

function fpStat(const path: RawByteString; var info: TStat): cint;
begin
  info.st_mode := 0;
  info.st_size := 0;
  info.st_mtime := rt_file_age(PAnsiChar(path));
  if rt_dir_exists(PAnsiChar(path)) <> 0 then
  begin
    info.st_mode := S_IFDIR or $1ED;
    Result := 0;
  end
  else if rt_file_exists(PAnsiChar(path)) <> 0 then
  begin
    info.st_mode := S_IFREG or $1A4;
    Result := 0;
  end
  else
    Result := -1;
end;

function fpAccess(const path: RawByteString; mode: cint): cint;
begin
  if (rt_file_exists(PAnsiChar(path)) <> 0) or (rt_dir_exists(PAnsiChar(path)) <> 0) then
    Result := 0
  else
    Result := -1;
end;

function fpS_ISDIR(m: mode_t): Boolean;
begin
  Result := (m and S_IFMT) = S_IFDIR;
end;

function fpS_ISREG(m: mode_t): Boolean;
begin
  Result := (m and S_IFMT) = S_IFREG;
end;

end.
