program TestMultiUnit;

uses
  u_math_helper;

var
  acc: TAccumulator;
begin
  WriteLn('init-val=', GUnitInitCount);
  WriteLn('sq=', u_math_helper.Square(9));
  acc := TAccumulator.Create(GUnitInitCount);
  acc.Add(Square(4));
  acc.Add(7);
  WriteLn('total=', acc.Total());
end.
