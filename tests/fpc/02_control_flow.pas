program t02_control_flow;
{$mode objfpc}
{$H+}
{$goto on}

label
  DoneLbl;

var
  i, sum, c: LongInt;
  s: AnsiString;
begin
  { if/else }
  sum := 0;
  for i := 1 to 10 do
    if (i mod 2) = 0 then
      sum := sum + i * 2
    else
      sum := sum + i;
  WriteLn(sum);

  { for downto + continue + break }
  sum := 0;
  for i := 20 downto 1 do
  begin
    if (i mod 3) = 0 then Continue;
    if i < 5 then Break;
    sum := sum + i;
  end;
  WriteLn(sum);

  { while }
  i := 1;
  c := 0;
  while i <= 64 do
  begin
    c := c + 1;
    i := i * 2;
  end;
  WriteLn(c);

  { repeat..until }
  i := 5;
  sum := 1;
  repeat
    sum := sum * i;
    Dec(i);
  until i = 0;
  WriteLn(sum);

  { ordinal case }
  for i := 0 to 6 do
  begin
    case i of
      0: Write('Z');
      1, 2: Write('A');
      3..5: Write('B');
    else
      Write('X');
    end;
  end;
  WriteLn;

  { string case }
  s := 'beta';
  case s of
    'alpha': WriteLn(1);
    'beta':  WriteLn(2);
    'gamma': WriteLn(3);
  else
    WriteLn(99);
  end;

  { goto / label }
  i := 42;
  goto DoneLbl;
  i := 999;
DoneLbl:
  WriteLn(i);
end.
