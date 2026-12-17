program ControlFlow(output);
label 100, 200;
var
  i, sum, r, u, w: integer;
  hit: integer;

procedure Outer(trigger: boolean);
  label 50;
  procedure Inner(depth: integer);
  begin
    if depth > 0 then
      Inner(depth - 1)
    else if trigger then
      goto 100
    else
      goto 50
  end;
begin
  Inner(3);
  hit := -999;
  50:
  hit := hit + 10
end;

begin
  sum := 0;
  for i := 1 to 10 do sum := sum + i;
  writeln('for_up=', sum:1);

  sum := 0;
  for i := 5 downto 1 do sum := sum + i * 2;
  writeln('for_down=', sum:1);

  u := 105; w := 42;
  while w <> 0 do begin
    r := u mod w; u := w; w := r
  end;
  writeln('gcd=', u:1);

  r := 1;
  repeat r := r * 2 until r >= 256;
  writeln('repeat=', r:1);

  sum := 0;
  for i := 1 to 5 do
    case i of
      1, 3: sum := sum + 10;
      2:    sum := sum + 100;
      4, 5: sum := sum + 1000
    end;
  writeln('case=', sum:1);

  i := 5000;
  case i of
    1:    r := 1;
    5000: r := 42
  end;
  writeln('sparse=', r:1);

  hit := 1;
  Outer(false);
  writeln('ipj_local=', hit:1);

  hit := 2;
  Outer(true);
  hit := -888;
  100:
  hit := hit + 100;
  goto 200;
  hit := -777;
  200:
  writeln('ipj_global=', hit:1)
end.
