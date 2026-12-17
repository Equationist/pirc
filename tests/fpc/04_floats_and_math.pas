program t04_floats_and_math;
{$mode objfpc}
{$H+}

var
  s1, s2: Single;
  d1, d2, r: Double;
begin
  s1 := 3.5;
  s2 := 2.0;
  WriteLn(Round((s1 + s2) * 10));
  WriteLn(Round((s1 - s2) * 10));
  WriteLn(Round((s1 * s2) * 10));
  WriteLn(Round((s1 / s2) * 100));

  d1 := 9.0;
  d2 := 2.25;
  WriteLn(Trunc(Sqrt(d1)));
  WriteLn(Round(Sqr(d2) * 100));
  WriteLn(Round(Abs(-12.75) * 100));
  WriteLn(Trunc(3.99), ' ', Trunc(-3.99));
  WriteLn(Round(3.6), ' ', Round(-3.6));

  r := Sin(0.0) + Cos(0.0);
  WriteLn(Round(r * 1000));
  WriteLn(Round(Ln(Exp(2.0)) * 1000));

  if d1 > d2 then WriteLn('gt') else WriteLn('le');
  if d2 < d1 then WriteLn('lt') else WriteLn('ge');
  if d1 = 9.0 then WriteLn('eq') else WriteLn('ne');
end.
