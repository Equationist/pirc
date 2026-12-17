unit u_fpc_helper;
{$mode objfpc}
{$H+}

interface

type
  TCounter = record
    Value: LongInt;
  end;

var
  HelperInitOrder: LongInt;

function HelperAdd(var c: TCounter; delta: LongInt): LongInt;

implementation

function HelperAdd(var c: TCounter; delta: LongInt): LongInt;
begin
  c.Value := c.Value + delta;
  Result := c.Value;
end;

initialization
  HelperInitOrder := 100;
  WriteLn('unit_init:', HelperInitOrder);

finalization
  WriteLn('unit_fini:', HelperInitOrder);
end.
