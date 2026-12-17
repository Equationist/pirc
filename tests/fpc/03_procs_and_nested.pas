program t03_procs_and_nested;
{$mode objfpc}
{$H+}

procedure SwapInts(var x, y: LongInt);
var
  t: LongInt;
begin
  t := x;
  x := y;
  y := t;
end;

procedure MakePair(a: LongInt; out sum, diff: LongInt);
begin
  sum := a + 10;
  diff := a - 10;
end;

function AddDefault(a: LongInt; b: LongInt = 5; c: LongInt = 10): LongInt;
begin
  Result := a + b + c;
end;

function Over(x: LongInt): LongInt; overload;
begin
  Result := x * 2;
end;

function Over(x, y: LongInt): LongInt; overload;
begin
  Result := x * 10 + y;
end;

function Fib(n: LongInt): LongInt;
begin
  if n <= 1 then Exit(n);
  Result := Fib(n - 1) + Fib(n - 2);
end;

function OuterCalc(base: LongInt): LongInt;
var
  acc: LongInt;

  procedure AddScaled(v, k: LongInt);
  begin
    acc := acc + (base + v) * k;
  end;

begin
  acc := 0;
  AddScaled(1, 2);
  AddScaled(3, 4);
  Result := acc;
end;

var
  x, y, s, d: LongInt;
begin
  x := 11; y := 22;
  SwapInts(x, y);
  WriteLn(x, ' ', y);

  MakePair(25, s, d);
  WriteLn(s, ' ', d);

  WriteLn(AddDefault(1));
  WriteLn(AddDefault(1, 2));
  WriteLn(AddDefault(1, 2, 3));

  WriteLn(Over(7));
  WriteLn(Over(3, 4));
  WriteLn(Fib(10));
  WriteLn(OuterCalc(5));
end.
