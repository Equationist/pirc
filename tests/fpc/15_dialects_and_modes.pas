program t15_dialects_and_modes;
{$mode delphi}
{$H+}

type
  TFunc = function(x: LongInt): LongInt;

function DoubleIt(x: LongInt): LongInt;
begin
  Result := x * 2;
end;

const
  TypedArr: array[0..3] of LongInt = (10, 20, 30, 40);

var
  fn: TFunc;
  full: LongWord;
  bytes: array[0..3] of Byte absolute full;
  i, sum: LongInt;
begin
  fn := DoubleIt; { Delphi mode: no @ needed }
  WriteLn(fn(21));

  sum := 0;
  for i := 0 to 3 do
    sum := sum + TypedArr[i];
  WriteLn(sum);

  full := $04030201;
  WriteLn(bytes[0], ' ', bytes[1], ' ', bytes[2], ' ', bytes[3]);
end.
