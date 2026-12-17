{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit objpas;

{$mode objfpc}
{$H-}

interface

type
  Integer = LongInt;
  PInteger = ^Integer;

function ParamStr(Param: Integer): AnsiString;

implementation

function ParamStr(Param: Integer): AnsiString;
begin
  Result := System.ParamStr(Param);
end;

end.
