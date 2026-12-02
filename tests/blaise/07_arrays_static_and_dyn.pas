program TestArraysStaticAndDyn;

const
  PRIMES: array[0..4] of Int32 = (2, 3, 5, 7, 11);

var
  sa: array[1..5] of Int32;
  da, db, dc: array of Int32;
  names: array of string;
  i, sum: Int32;
  s: string;
begin
  for i := 1 to 5 do
    sa[i] := i * 10;
  sum := 0;
  for i in sa do
    sum := sum + i;
  WriteLn('static=', sum, ' low=', Low(sa), ' high=', High(sa), ' len=', Length(sa));

  sum := 0;
  for i := 0 to High(PRIMES) do
    sum := sum + PRIMES[i];
  WriteLn('const=', sum);

  SetLength(da, 4);
  for i := 0 to High(da) do
    da[i] := (i + 1) * 3;
  WriteLn('dyn=', Length(da), ',', High(da), ',', da[0], ',', da[3]);

  db := Copy(da, 1, 2);
  WriteLn('copy=', Length(db), ':', db[0], ',', db[1]);

  dc := da + db;
  sum := 0;
  for i in dc do
    sum := sum + i;
  WriteLn('concat=', Length(dc), ' sum=', sum);

  Delete(dc, 2, 2);
  WriteLn('del=', Length(dc), ':', dc[0], ',', dc[1], ',', dc[2], ',', dc[3]);

  Insert([99, 100], dc, 1);
  WriteLn('ins=', Length(dc), ':', dc[0], ',', dc[1], ',', dc[2], ',', dc[3]);

  SetLength(names, 3);
  names[0] := 'one';
  names[1] := 'two';
  names[2] := 'three';
  s := '';
  for i := 0 to High(names) do
  begin
    if i > 0 then s := s + '-';
    s := s + names[i];
  end;
  WriteLn('names=', s);
end.
