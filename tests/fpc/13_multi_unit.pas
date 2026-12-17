program t13_multi_unit;
{$mode objfpc}
{$H+}

uses u_fpc_helper;

var
  c: TCounter;
begin
  c.Value := HelperInitOrder;
  WriteLn(HelperAdd(c, 23));
  WriteLn(HelperAdd(c, 45));
  HelperInitOrder := c.Value;
end.
