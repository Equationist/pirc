{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit SysUtils;

{$mode objfpc}
{$H+}

interface

uses Strings;

const
  faReadOnly  = $00000001;
  faHidden    = $00000002;
  faSysFile   = $00000004;
  faVolumeId  = $00000008;
  faDirectory = $00000010;
  faArchive   = $00000020;
  faSymLink   = $00000040;
  faAnyFile   = $0000003F;

  fmOpenRead       = $0000;
  fmOpenWrite      = $0001;
  fmOpenReadWrite  = $0002;
  fmShareCompat    = $0000;
  fmShareExclusive = $0010;
  fmShareDenyWrite = $0020;
  fmShareDenyRead  = $0030;
  fmShareDenyNone  = $0040;

type
  TSysCharSet = set of AnsiChar;
  TDateTime = Double;
  TSystemTime = record
    Year, Month, DayOfWeek, Day: Word;
    Hour, Minute, Second, MilliSecond: Word;
  end;

  TSearchRec = record
    Time: Int64;
    Size: Int64;
    Attr: LongInt;
    Name: AnsiString;
    ExcludeAttr: LongInt;
    FindHandle: Pointer;
  end;
  TRawByteSearchRec = TSearchRec;
  TUnicodeSearchRec = TSearchRec;

  Exception = class(TObject)
  private
    FMessage: AnsiString;
  public
    constructor Create(const Msg: AnsiString);
    constructor CreateFmt(const Msg: AnsiString; const Args: array of const);
    property Message: AnsiString read FMessage write FMessage;
  end;
  ExceptClass = class of Exception;

  EAbort = class(Exception);
  EOutOfMemory = class(Exception);
  EInOutError = class(Exception)
  public
    ErrorCode: Integer;
  end;
  EOSError = class(Exception)
  public
    ErrorCode: LongInt;
  end;
  EConvertError = class(Exception);
  ERangeError = class(Exception);
  EDivByZero = class(Exception);
  EInvalidOp = class(Exception);
  EInvalidCast = class(Exception);
  EAccessViolation = class(Exception);
  EAssertionFailed = class(Exception);

  TExecuteFlags = set of (ExecInheritsHandles);
  TReplaceFlags = set of (rfReplaceAll, rfIgnoreCase);

procedure GetLocalTime(var SystemTime: TSystemTime);
function IntToStr(Value: Int64): AnsiString; overload;
function IntToStr(Value: LongInt): AnsiString; overload;
function IntToStr(Value: QWord): AnsiString; overload;
function IntToHex(Value: Int64; Digits: Integer): AnsiString; overload;
function IntToHex(Value: QWord; Digits: Integer): AnsiString; overload;
function StrToInt(const S: AnsiString): LongInt;
function StrToIntDef(const S: AnsiString; Default: LongInt): LongInt;
function TryStrToInt(const S: AnsiString; out Value: LongInt): Boolean;
function StrToInt64(const S: AnsiString): Int64;
function StrToInt64Def(const S: AnsiString; Default: Int64): Int64;
function TryStrToInt64(const S: AnsiString; out Value: Int64): Boolean;
function TryStrToQWord(const S: AnsiString; out Value: QWord): Boolean;
function FloatToStr(Value: Double): AnsiString;
function UpperCase(const S: AnsiString): AnsiString;
function LowerCase(const S: AnsiString): AnsiString;
function Trim(const S: AnsiString): AnsiString;
function CompareText(const S1, S2: AnsiString): LongInt;
function CompareStr(const S1, S2: AnsiString): LongInt;
function SameText(const S1, S2: AnsiString): Boolean;
function AnsiCompareStr(const S1, S2: AnsiString): LongInt;
function AnsiCompareText(const S1, S2: AnsiString): LongInt;
function AnsiCompareFileName(const S1, S2: AnsiString): LongInt;
function SameFileName(const S1, S2: AnsiString): Boolean;
function AnsiUpperCase(const S: AnsiString): AnsiString;
function AnsiLowerCase(const S: AnsiString): AnsiString;
function FileExists(const FileName: AnsiString): Boolean;
function DirectoryExists(const Directory: AnsiString): Boolean;
function FileAge(const FileName: AnsiString): LongInt;
function FileGetDate(Handle: LongInt): LongInt;
function FileSetDate(const FileName: AnsiString; Age: LongInt): LongInt; overload;
function FileSetDate(Handle: LongInt; Age: LongInt): LongInt; overload;
function DeleteFile(const FileName: AnsiString): Boolean;
function RenameFile(const OldName, NewName: AnsiString): Boolean;
function GetCurrentDir: AnsiString;
function SetCurrentDir(const NewDir: AnsiString): Boolean;
function ExpandFileName(const FileName: AnsiString): AnsiString;
function ExtractFilePath(const FileName: AnsiString): AnsiString;
function ExtractFileDir(const FileName: AnsiString): AnsiString;
function ExtractFileName(const FileName: AnsiString): AnsiString;
function ExtractFileExt(const FileName: AnsiString): AnsiString;
function ChangeFileExt(const FileName, Extension: AnsiString): AnsiString;
function IncludeTrailingPathDelimiter(const S: AnsiString): AnsiString;
function ExcludeTrailingPathDelimiter(const S: AnsiString): AnsiString;
function SetDirSeparators(const FileName: AnsiString): AnsiString;
procedure DoDirSeparators(var FileName: AnsiString);
function GetEnvironmentVariable(const EnvVar: AnsiString): AnsiString;
function FindFirst(const Path: AnsiString; Attr: LongInt; out Rslt: TSearchRec): LongInt;
function FindNext(var Rslt: TSearchRec): LongInt;
procedure FindClose(var F: TSearchRec);
function Format(const Fmt: AnsiString; const Args: array of const): AnsiString;
function StrPas(P: PAnsiChar): AnsiString;
function StrScan(P: PAnsiChar; C: AnsiChar): PAnsiChar;
function StrRScan(P: PAnsiChar; C: AnsiChar): PAnsiChar;
procedure FreeAndNil(var obj);
function ExecuteProcess(const Path: AnsiString; const ComLine: AnsiString; Flags: TExecuteFlags = []): LongInt; overload;
function ExecuteProcess(const Path: AnsiString; const ComLine: array of AnsiString; Flags: TExecuteFlags = []): LongInt; overload;
function CreateDir(const NewDir: AnsiString): Boolean;
function ForceDirectories(const Dir: AnsiString): Boolean;
function GetLastOSError: LongInt;
function SysErrorMessage(ErrorCode: LongInt): AnsiString;
function StringReplace(const S, OldPattern, NewPattern: AnsiString; Flags: TReplaceFlags): AnsiString;
function FileDateToDateTime(Filedate: LongInt): TDateTime;
function DateTimeToFileDate(DateTime: TDateTime): LongInt;
procedure DecodeDate(Date: TDateTime; out Year, Month, Day: Word);
procedure DecodeTime(Time: TDateTime; out Hour, Minute, Second, MilliSecond: Word);
function Now: TDateTime;

implementation

function rt_int_to_str(v: Int64): AnsiString; cdecl; external 'c' name 'fpc_pir_int_to_str';
function rt_uint_to_str(v: QWord): AnsiString; cdecl; external 'c' name 'fpc_pir_uint_to_str';
function rt_float_to_str(v: Double): AnsiString; cdecl; external 'c' name 'fpc_pir_float_to_str';
function rt_format_float(v: Double; prec: LongInt; spec: Byte): AnsiString; cdecl; external 'c' name 'fpc_pir_format_float';
function rt_int_to_hex(v: QWord; d: LongInt): AnsiString; cdecl; external 'c' name 'fpc_pir_int_to_hex';
function rt_val_int(s: PAnsiChar; var code: LongInt): Int64; cdecl; external 'c' name 'fpc_pir_val_sint';
function rt_val_uint(s: PAnsiChar; var code: LongInt): QWord; cdecl; external 'c' name 'fpc_pir_val_uint';
function rt_ansi_upcase(const s: AnsiString): AnsiString; cdecl; external 'c' name 'fpc_pir_ansi_upcase';
function rt_ansi_lowercase(const s: AnsiString): AnsiString; cdecl; external 'c' name 'fpc_pir_ansi_lowercase';
function rt_ansi_cmp(const a, b: AnsiString): LongInt; cdecl; external 'c' name 'fpc_pir_ansi_cmp';
function rt_file_exists(p: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_file_exists';
function rt_dir_exists(p: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_dir_exists';
function rt_file_age(p: PAnsiChar): Int64; cdecl; external 'c' name 'fpc_pir_file_age';
function rt_delete_file(p: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_delete_file';
function rt_rename_file(o, n: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_rename_file';
function rt_get_current_dir: AnsiString; cdecl; external 'c' name 'fpc_pir_get_current_dir';
function rt_set_current_dir(p: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_set_current_dir';
function rt_expand_filename(p: PAnsiChar): AnsiString; cdecl; external 'c' name 'fpc_pir_expand_filename';
function rt_getenv(p: PAnsiChar): AnsiString; cdecl; external 'c' name 'fpc_pir_getenv';
procedure rt_get_local_time(var y, m, d, hh, mm, ss, ms: Word); cdecl; external 'c' name 'fpc_pir_get_local_time';
function rt_system(cmd: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_system';
function rt_mkdir(p: PAnsiChar): LongInt; cdecl; external 'c' name 'fpc_pir_mkdir';
function rt_find_first(path: PAnsiChar; mask: LongInt; out h: Pointer; out nm: AnsiString; out attr: LongInt; out sz: Int64; out tm: Int64): LongInt; cdecl; external 'c' name 'fpc_pir_find_first';
function rt_find_next(h: Pointer; out nm: AnsiString; out attr: LongInt; out sz: Int64; out tm: Int64): LongInt; cdecl; external 'c' name 'fpc_pir_find_next';
procedure rt_find_close(h: Pointer); cdecl; external 'c' name 'fpc_pir_find_close';

constructor Exception.Create(const Msg: AnsiString);
begin
  FMessage := Msg;
end;

constructor Exception.CreateFmt(const Msg: AnsiString; const Args: array of const);
begin
  FMessage := Format(Msg, Args);
end;

procedure GetLocalTime(var SystemTime: TSystemTime);
begin
  SystemTime.DayOfWeek := 0;
  rt_get_local_time(SystemTime.Year, SystemTime.Month, SystemTime.Day,
                    SystemTime.Hour, SystemTime.Minute, SystemTime.Second, SystemTime.MilliSecond);
end;

function IntToStr(Value: Int64): AnsiString;
begin
  Result := rt_int_to_str(Value);
end;

function IntToStr(Value: LongInt): AnsiString;
begin
  Result := rt_int_to_str(Int64(Value));
end;

function IntToStr(Value: QWord): AnsiString;
begin
  Result := rt_uint_to_str(Value);
end;

function IntToHex(Value: Int64; Digits: Integer): AnsiString;
begin
  Result := rt_int_to_hex(QWord(Value), LongInt(Digits));
end;

function IntToHex(Value: QWord; Digits: Integer): AnsiString;
begin
  Result := rt_int_to_hex(Value, LongInt(Digits));
end;

function StrToInt(const S: AnsiString): LongInt;
var
  code: LongInt;
  v: Int64;
begin
  v := rt_val_int(PAnsiChar(S), code);
  if code <> 0 then raise EConvertError.Create('Invalid integer: ' + S);
  Result := LongInt(v);
end;

function StrToIntDef(const S: AnsiString; Default: LongInt): LongInt;
var
  code: LongInt;
  v: Int64;
begin
  v := rt_val_int(PAnsiChar(S), code);
  if code <> 0 then Result := Default else Result := LongInt(v);
end;

function StrToInt64(const S: AnsiString): Int64;
var
  code: LongInt;
begin
  Result := rt_val_int(PAnsiChar(S), code);
  if code <> 0 then raise EConvertError.Create('Invalid int64: ' + S);
end;

function StrToInt64Def(const S: AnsiString; Default: Int64): Int64;
var
  code: LongInt;
begin
  Result := rt_val_int(PAnsiChar(S), code);
  if code <> 0 then Result := Default;
end;

function TryStrToInt(const S: AnsiString; out Value: LongInt): Boolean;
var
  code: LongInt;
  v: Int64;
begin
  v := rt_val_int(PAnsiChar(S), code);
  Value := LongInt(v);
  Result := code = 0;
end;

function TryStrToInt64(const S: AnsiString; out Value: Int64): Boolean;
var
  code: LongInt;
begin
  Value := rt_val_int(PAnsiChar(S), code);
  Result := code = 0;
end;

function TryStrToQWord(const S: AnsiString; out Value: QWord): Boolean;
var
  code: LongInt;
begin
  Value := rt_val_uint(PAnsiChar(S), code);
  Result := code = 0;
end;

function FloatToStr(Value: Double): AnsiString;
begin
  Result := rt_float_to_str(Value);
end;

function UpperCase(const S: AnsiString): AnsiString;
begin
  Result := rt_ansi_upcase(S);
end;

function LowerCase(const S: AnsiString): AnsiString;
begin
  Result := rt_ansi_lowercase(S);
end;

function Trim(const S: AnsiString): AnsiString;
var
  lo, hi: SizeInt;
begin
  lo := 1;
  hi := Length(S);
  while (lo <= hi) and (Byte(S[lo]) <= 32) do lo := lo + 1;
  while (hi >= lo) and (Byte(S[hi]) <= 32) do hi := hi - 1;
  if lo > hi then Result := ''
  else Result := Copy(S, lo, hi - lo + 1);
end;

function CompareText(const S1, S2: AnsiString): LongInt;
begin
  Result := rt_ansi_cmp(rt_ansi_upcase(S1), rt_ansi_upcase(S2));
end;

function CompareStr(const S1, S2: AnsiString): LongInt;
begin
  Result := rt_ansi_cmp(S1, S2);
end;

function SameText(const S1, S2: AnsiString): Boolean;
begin
  Result := CompareText(S1, S2) = 0;
end;

function AnsiCompareStr(const S1, S2: AnsiString): LongInt;
begin
  Result := CompareStr(S1, S2);
end;

function AnsiCompareText(const S1, S2: AnsiString): LongInt;
begin
  Result := CompareText(S1, S2);
end;

function AnsiCompareFileName(const S1, S2: AnsiString): LongInt;
begin
  Result := CompareStr(S1, S2);
end;

function SameFileName(const S1, S2: AnsiString): Boolean;
begin
  Result := CompareStr(S1, S2) = 0;
end;

function AnsiUpperCase(const S: AnsiString): AnsiString;
begin
  Result := UpperCase(S);
end;

function AnsiLowerCase(const S: AnsiString): AnsiString;
begin
  Result := LowerCase(S);
end;

function FileExists(const FileName: AnsiString): Boolean;
begin
  Result := rt_file_exists(PAnsiChar(FileName)) <> 0;
end;

function DirectoryExists(const Directory: AnsiString): Boolean;
begin
  Result := rt_dir_exists(PAnsiChar(Directory)) <> 0;
end;

function FileAge(const FileName: AnsiString): LongInt;
begin
  Result := LongInt(rt_file_age(PAnsiChar(FileName)));
end;

function FileGetDate(Handle: LongInt): LongInt;
begin
  Result := 0;
end;

function FileSetDate(const FileName: AnsiString; Age: LongInt): LongInt;
begin
  Result := 0;
end;

function FileSetDate(Handle: LongInt; Age: LongInt): LongInt;
begin
  Result := 0;
end;

function DeleteFile(const FileName: AnsiString): Boolean;
begin
  Result := rt_delete_file(PAnsiChar(FileName)) <> 0;
end;

function RenameFile(const OldName, NewName: AnsiString): Boolean;
begin
  Result := rt_rename_file(PAnsiChar(OldName), PAnsiChar(NewName)) <> 0;
end;

function GetCurrentDir: AnsiString;
begin
  Result := rt_get_current_dir();
end;

function SetCurrentDir(const NewDir: AnsiString): Boolean;
begin
  Result := rt_set_current_dir(PAnsiChar(NewDir)) <> 0;
end;

function ExpandFileName(const FileName: AnsiString): AnsiString;
begin
  Result := rt_expand_filename(PAnsiChar(FileName));
end;

function ExtractFilePath(const FileName: AnsiString): AnsiString;
var
  i: SizeInt;
begin
  for i := Length(FileName) downto 1 do
    if (FileName[i] = '/') or (FileName[i] = '\') then
      Exit(Copy(FileName, 1, i));
  Result := '';
end;

function ExtractFileDir(const FileName: AnsiString): AnsiString;
var
  i: SizeInt;
begin
  for i := Length(FileName) downto 1 do
    if (FileName[i] = '/') or (FileName[i] = '\') then
    begin
      if i = 1 then Exit('/')
      else Exit(Copy(FileName, 1, i - 1));
    end;
  Result := '';
end;

function ExtractFileName(const FileName: AnsiString): AnsiString;
var
  i: SizeInt;
begin
  for i := Length(FileName) downto 1 do
    if (FileName[i] = '/') or (FileName[i] = '\') then
      Exit(Copy(FileName, i + 1, Length(FileName) - i));
  Result := FileName;
end;

function ExtractFileExt(const FileName: AnsiString): AnsiString;
var
  i: SizeInt;
begin
  for i := Length(FileName) downto 1 do
  begin
    if FileName[i] = '.' then Exit(Copy(FileName, i, Length(FileName) - i + 1));
    if (FileName[i] = '/') or (FileName[i] = '\') then Break;
  end;
  Result := '';
end;

function ChangeFileExt(const FileName, Extension: AnsiString): AnsiString;
var
  i: SizeInt;
begin
  for i := Length(FileName) downto 1 do
  begin
    if FileName[i] = '.' then Exit(Copy(FileName, 1, i - 1) + Extension);
    if (FileName[i] = '/') or (FileName[i] = '\') then Break;
  end;
  Result := FileName + Extension;
end;

function IncludeTrailingPathDelimiter(const S: AnsiString): AnsiString;
begin
  if (Length(S) > 0) and (S[Length(S)] = '/') then Result := S
  else Result := S + '/';
end;

function SetDirSeparators(const FileName: AnsiString): AnsiString;
var
  i: LongInt;
begin
  Result := FileName;
  for i := 1 to Length(Result) do
    if Result[i] = '\' then Result[i] := '/';
end;

procedure DoDirSeparators(var FileName: AnsiString);
begin
  FileName := SetDirSeparators(FileName);
end;

function ExcludeTrailingPathDelimiter(const S: AnsiString): AnsiString;
begin
  if (Length(S) > 1) and (S[Length(S)] = '/') then Result := Copy(S, 1, Length(S) - 1)
  else Result := S;
end;

function GetEnvironmentVariable(const EnvVar: AnsiString): AnsiString;
begin
  Result := rt_getenv(PAnsiChar(EnvVar));
end;

function FindFirst(const Path: AnsiString; Attr: LongInt; out Rslt: TSearchRec): LongInt;
begin
  Rslt.Time := 0; Rslt.Size := 0; Rslt.Attr := 0;
  Rslt.Name := ''; Rslt.ExcludeAttr := 0; Rslt.FindHandle := nil;
  Result := rt_find_first(PAnsiChar(Path), Attr, Rslt.FindHandle, Rslt.Name, Rslt.Attr, Rslt.Size, Rslt.Time);
end;

function FindNext(var Rslt: TSearchRec): LongInt;
begin
  Result := rt_find_next(Rslt.FindHandle, Rslt.Name, Rslt.Attr, Rslt.Size, Rslt.Time);
end;

procedure FindClose(var F: TSearchRec);
begin
  if F.FindHandle <> nil then
  begin
    rt_find_close(F.FindHandle);
    F.FindHandle := nil;
  end;
end;

function Format(const Fmt: AnsiString; const Args: array of const): AnsiString;
{$ifdef FPC_PIR_STAGE0}
begin
  Result := Fmt;
end;
{$else}
var
  I, N, AI, Width, Prec, Pad, K: SizeInt;
  LeftAlign, ZeroPad: Boolean;
  Spec: AnsiChar;
  ValStr: AnsiString;
  VInt: Int64;
  VUInt: QWord;
  VFlt: Double;
begin
  Result := '';
  N := Length(Fmt);
  I := 1;
  AI := 0;
  while I <= N do
  begin
    if Fmt[I] <> '%' then
    begin
      Result := Result + Fmt[I];
      I := I + 1;
      Continue;
    end;
    I := I + 1;
    if (I <= N) and (Fmt[I] = '%') then
    begin
      Result := Result + '%';
      I := I + 1;
      Continue;
    end;
    LeftAlign := False;
    ZeroPad := False;
    Width := 0;
    Prec := -1;
    if (I <= N) and (Fmt[I] = '-') then
    begin
      LeftAlign := True;
      I := I + 1;
    end;
    if (I <= N) and (Fmt[I] = '0') then ZeroPad := True;
    while (I <= N) and (Fmt[I] >= '0') and (Fmt[I] <= '9') do
    begin
      Width := Width * 10 + (Ord(Fmt[I]) - Ord('0'));
      I := I + 1;
    end;
    if (I <= N) and (Fmt[I] = '.') then
    begin
      I := I + 1;
      Prec := 0;
      while (I <= N) and (Fmt[I] >= '0') and (Fmt[I] <= '9') do
      begin
        Prec := Prec * 10 + (Ord(Fmt[I]) - Ord('0'));
        I := I + 1;
      end;
    end;
    if I > N then Break;
    Spec := Fmt[I];
    I := I + 1;
    ValStr := '';
    if AI <= High(Args) then
    begin
      if (Spec = 'd') or (Spec = 'D') then
      begin
        case Args[AI].VType of
          vtInteger: VInt := Args[AI].VInteger;
          vtInt64:   if Args[AI].VInt64 <> nil then VInt := Args[AI].VInt64^ else VInt := 0;
          vtQWord:   if Args[AI].VQWord <> nil then VInt := Int64(Args[AI].VQWord^) else VInt := 0;
        else
          VInt := Args[AI].VInteger;
        end;
        ValStr := IntToStr(VInt);
        if (Prec > Length(ValStr)) then
          while Length(ValStr) < Prec do ValStr := '0' + ValStr;
      end
      else if (Spec = 'u') or (Spec = 'U') then
      begin
        case Args[AI].VType of
          vtInteger: VUInt := QWord(Cardinal(Args[AI].VInteger));
          vtQWord:   if Args[AI].VQWord <> nil then VUInt := Args[AI].VQWord^ else VUInt := 0;
          vtInt64:   if Args[AI].VInt64 <> nil then VUInt := QWord(Args[AI].VInt64^) else VUInt := 0;
        else
          VUInt := QWord(Cardinal(Args[AI].VInteger));
        end;
        ValStr := rt_uint_to_str(VUInt);
        if (Prec > Length(ValStr)) then
          while Length(ValStr) < Prec do ValStr := '0' + ValStr;
      end
      else if (Spec = 'x') or (Spec = 'X') then
      begin
        case Args[AI].VType of
          vtInteger: VUInt := QWord(Cardinal(Args[AI].VInteger));
          vtQWord:   if Args[AI].VQWord <> nil then VUInt := Args[AI].VQWord^ else VUInt := 0;
          vtInt64:   if Args[AI].VInt64 <> nil then VUInt := QWord(Args[AI].VInt64^) else VUInt := 0;
        else
          VUInt := QWord(Cardinal(Args[AI].VInteger));
        end;
        if Prec > 0 then ValStr := IntToHex(VUInt, Prec)
        else if Width > 0 then ValStr := IntToHex(VUInt, Width)
        else ValStr := IntToHex(VUInt, 1);
        if Spec = 'x' then ValStr := LowerCase(ValStr);
      end
      else if (Spec = 's') or (Spec = 'S') then
      begin
        case Args[AI].VType of
          vtAnsiString: if Args[AI].VAnsiString <> nil then ValStr := AnsiString(Args[AI].VAnsiString);
          vtString:     if Args[AI].VString <> nil then ValStr := Args[AI].VString^;
          vtPChar:      if Args[AI].VPChar <> nil then ValStr := AnsiString(Args[AI].VPChar);
          vtChar:       ValStr := Args[AI].VChar;
        else
          ValStr := '';
        end;
        if (Prec >= 0) and (Prec < Length(ValStr)) then
          ValStr := Copy(ValStr, 1, Prec);
      end
      else if (Spec = 'f') or (Spec = 'F') or (Spec = 'g') or (Spec = 'G') or (Spec = 'e') or (Spec = 'E') then
      begin
        case Args[AI].VType of
          vtExtended: if Args[AI].VExtended <> nil then VFlt := Args[AI].VExtended^ else VFlt := 0.0;
          vtInt64:    if Args[AI].VInt64 <> nil then VFlt := Double(Args[AI].VInt64^) else VFlt := 0.0;
          vtQWord:    if Args[AI].VQWord <> nil then VFlt := Double(Args[AI].VQWord^) else VFlt := 0.0;
        else
          VFlt := Double(Args[AI].VInteger);
        end;
        ValStr := rt_format_float(VFlt, LongInt(Prec), Byte(Spec));
      end
      else if (Spec = 'c') or (Spec = 'C') then
        ValStr := Args[AI].VChar;
      AI := AI + 1;
    end;
    Pad := Width - Length(ValStr);
    if (not LeftAlign) and (Pad > 0) then
    begin
      for K := 1 to Pad do
        if ZeroPad then Result := Result + '0' else Result := Result + ' ';
    end;
    Result := Result + ValStr;
    if LeftAlign and (Pad > 0) then
      for K := 1 to Pad do Result := Result + ' ';
  end;
end;
{$endif}

function StrPas(P: PAnsiChar): AnsiString;
begin
  if P = nil then Result := ''
  else Result := AnsiString(P);
end;

function StrScan(P: PAnsiChar; C: AnsiChar): PAnsiChar;
begin
  Result := Strings.StrScan(P, C);
end;

function StrRScan(P: PAnsiChar; C: AnsiChar): PAnsiChar;
begin
  Result := Strings.StrRScan(P, C);
end;

procedure FreeAndNil(var obj);
var
  p: ^TObject;
begin
  p := @obj;
  if p^ <> nil then
  begin
    p^.Free;
    p^ := nil;
  end;
end;

function ExecuteProcess(const Path: AnsiString; const ComLine: AnsiString; Flags: TExecuteFlags): LongInt;
var
  cmd: AnsiString;
begin
  if Length(ComLine) > 0 then cmd := Path + ' ' + ComLine else cmd := Path;
  Result := rt_system(PAnsiChar(cmd));
end;

function ExecuteProcess(const Path: AnsiString; const ComLine: array of AnsiString; Flags: TExecuteFlags): LongInt;
var
  cmd: AnsiString;
  i: LongInt;
begin
  cmd := Path;
  for i := 0 to High(ComLine) do
    cmd := cmd + ' ' + ComLine[i];
  Result := rt_system(PAnsiChar(cmd));
end;

function CreateDir(const NewDir: AnsiString): Boolean;
begin
  Result := rt_mkdir(PAnsiChar(NewDir)) <> 0;
end;

function ForceDirectories(const Dir: AnsiString): Boolean;
var
  i: LongInt;
  sub: AnsiString;
begin
  if (Length(Dir) = 0) or DirectoryExists(Dir) then
  begin
    Result := True;
    Exit;
  end;
  for i := 2 to Length(Dir) do
  begin
    if Dir[i] = '/' then
    begin
      sub := Copy(Dir, 1, i - 1);
      if not DirectoryExists(sub) then rt_mkdir(PAnsiChar(sub));
    end;
  end;
  Result := rt_mkdir(PAnsiChar(Dir)) <> 0;
end;

function GetLastOSError: LongInt;
begin
  Result := 0;
end;

function SysErrorMessage(ErrorCode: LongInt): AnsiString;
begin
  Result := 'OS error ' + IntToStr(ErrorCode);
end;

function StringReplace(const S, OldPattern, NewPattern: AnsiString; Flags: TReplaceFlags): AnsiString;
var
  p: LongInt;
  rem, searchRem, searchPat: AnsiString;
begin
  Result := '';
  rem := S;
  if Length(OldPattern) = 0 then
  begin
    Result := S;
    Exit;
  end;
  if rfIgnoreCase in Flags then
  begin
    searchRem := UpperCase(rem);
    searchPat := UpperCase(OldPattern);
  end
  else
  begin
    searchRem := rem;
    searchPat := OldPattern;
  end;
  p := Pos(searchPat, searchRem);
  while p > 0 do
  begin
    Result := Result + Copy(rem, 1, p - 1) + NewPattern;
    rem := Copy(rem, p + Length(OldPattern), Length(rem));
    if not (rfReplaceAll in Flags) then Break;
    searchRem := Copy(searchRem, p + Length(OldPattern), Length(searchRem));
    p := Pos(searchPat, searchRem);
  end;
  Result := Result + rem;
end;

function FileDateToDateTime(Filedate: LongInt): TDateTime;
begin
  Result := Double(Filedate);
end;

function DateTimeToFileDate(DateTime: TDateTime): LongInt;
begin
  Result := Trunc(DateTime);
end;

procedure DecodeDate(Date: TDateTime; out Year, Month, Day: Word);
begin
  Year := 2026; Month := 1; Day := 1;
end;

procedure DecodeTime(Time: TDateTime; out Hour, Minute, Second, MilliSecond: Word);
begin
  Hour := 0; Minute := 0; Second := 0; MilliSecond := 0;
end;

function Now: TDateTime;
begin
  Result := 0.0;
end;

end.
