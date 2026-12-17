program t07_arrays_and_dynarrays;
{$mode objfpc}
{$H+}

function SumOpen(const arr: array of LongInt): LongInt;
var
  i: LongInt;
begin
  Result := 0;
  for i := Low(arr) to High(arr) do
    Result := Result + arr[i];
end;

var
  a: array[3..7] of LongInt;
  m: array[1..2, 1..3] of LongInt;
  d, d2: array of LongInt;
  i, j, total: LongInt;
begin
  for i := 3 to 7 do
    a[i] := i * i;
  WriteLn(a[3], ' ', a[7], ' ', SumOpen(a));

  total := 0;
  for i := 1 to 2 do
    for j := 1 to 3 do
    begin
      m[i, j] := i * 10 + j;
      total := total + m[i, j];
    end;
  WriteLn(m[1, 1], ' ', m[2, 3], ' ', total);

  SetLength(d, 5);
  for i := 0 to High(d) do
    d[i] := (i + 1) * 10;
  WriteLn(Length(d), ' ', High(d), ' ', SumOpen(d));

  d2 := Copy(d, 1, 3);
  WriteLn(Length(d2), ' ', d2[0], ' ', d2[1], ' ', d2[2]);

  SetLength(d, 7);
  d[5] := 60;
  d[6] := 70;
  WriteLn(Length(d), ' ', SumOpen(d));
  WriteLn(SumOpen([1, 2, 3, 4]));
end.
