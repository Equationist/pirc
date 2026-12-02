program TestControlFlow;

function Classify(n: Int32): string;
begin
  case n of
    0: Exit('zero');
    1..5: Exit('small');
    6, 7, 8: Result := 'mid';
  else
    Result := 'other';
  end;
end;

function SideEffect(var counter: Int32): Boolean;
begin
  Inc(counter);
  Result := True;
end;

var
  i, sum, cnt: Int32;
  s: string;
begin
  sum := 0;
  for i := 1 to 10 do
  begin
    if i = 3 then Continue;
    if i = 8 then Break;
    sum := sum + i;
  end;
  WriteLn('for-to=', sum);

  sum := 0;
  for i := 5 downto 1 do
    sum := sum * 10 + i;
  WriteLn('for-downto=', sum);

  i := 0;
  sum := 0;
  while i < 5 do
  begin
    Inc(i);
    sum := sum + i * i;
  end;
  WriteLn('while=', sum);

  i := 0;
  repeat
    Inc(i);
  until i >= 4;
  WriteLn('repeat=', i);

  WriteLn(Classify(0), ',', Classify(3), ',', Classify(7), ',', Classify(99));

  s := 'beta';
  case s of
    'alpha': WriteLn('A');
    'beta':  WriteLn('B');
  else
    WriteLn('Z');
  end;

  cnt := 0;
  if False and SideEffect(cnt) then WriteLn('bad');
  if True or SideEffect(cnt) then WriteLn('short-circuit cnt=', cnt);
end.
