{
  Copyright (c) 2026 Ummon Karpe
  SPDX-License-Identifier: MIT
}
unit unixcp;

{$mode objfpc}
{$H-}

interface

function GetSystemCodePage: Word;

implementation

function GetSystemCodePage: Word;
begin
  Result := 65001;
end;

end.
