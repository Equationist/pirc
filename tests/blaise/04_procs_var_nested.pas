program TestProcsVarNested;

function Fib(n: Int32): Int32;
begin
  if n <= 1 then Exit(n);
  Result := Fib(n - 1) + Fib(n - 2);
end;

procedure Swap(var a, b: Int32);
var
  t: Int32;
begin
  t := a;
  a := b;
  b := t;
end;

function Add(a: Int32; b: Int32 = 10): Int32; overload;
begin
  Result := a + b;
end;

function Add(a, b, c: Int32): Int32; overload;
begin
  Result := a + b + c;
end;

function SumOpen(const arr: array of Int32): Int32;
var
  i: Int;
begin
  Result := 0;
  for i := 0 to High(arr) do
    Result := Result + arr[i];
end;

function NestedAccum(n: Int32): Int32;
var
  total: Int32;

  procedure AddStep(k: Int32);
  begin
    total := total + k;
  end;

var
  i: Int32;
begin
  total := 0;
  for i := 1 to n do
    AddStep(i * 2);
  Result := total;
end;

var
  x, y: Int32;
  fixed: array[0..3] of Int32;
begin
  WriteLn('fib10=', Fib(10));
  x := 11;
  y := 22;
  Swap(x, y);
  WriteLn('swap=', x, ',', y);
  WriteLn('overload=', Add(5), ',', Add(5, 6), ',', Add(1, 2, 3));
  fixed[0] := 10; fixed[1] := 20; fixed[2] := 30; fixed[3] := 40;
  WriteLn('open-lit=', SumOpen([1, 2, 3, 4, 5]));
  WriteLn('open-arr=', SumOpen(fixed));
  WriteLn('nested=', NestedAccum(5));
end.
