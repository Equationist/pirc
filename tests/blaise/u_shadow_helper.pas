unit u_shadow_helper;

interface

type
  TUnitByte = Byte;

var
  GSharedName: Int32;
  GUnitOnly: Int32;
  GUnitTag: string;

function ReadUnitGlobal: Int32;
procedure WriteUnitGlobal(V: Int32);
function ReadUnitTag: string;

implementation

function ReadUnitGlobal: Int32;
begin
  Result := GSharedName;
end;

procedure WriteUnitGlobal(V: Int32);
begin
  GSharedName := V;
end;

function ReadUnitTag: string;
begin
  Result := GUnitTag;
end;

initialization
  GSharedName := 111;
  GUnitOnly := 222;
  GUnitTag := 'unit-tag';
finalization
  WriteLn('shadow-unit-fini:', GSharedName);
end.
