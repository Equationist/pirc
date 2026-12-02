program TestFloatsAndMath;

var
  x, y, z: Float64;
  f: Float32;
begin
  x := 3.5;
  y := 2.0;
  z := x + y;
  WriteLn(z);
  WriteLn(x - y);
  WriteLn(x * y);
  WriteLn(7 / 2);
  WriteLn(-x);
  WriteLn(Abs(-9.25));
  WriteLn(Sqrt(16.0));
  WriteLn(Trunc(3.9), ' ', Trunc(-3.9));
  WriteLn(Round(2.6), ' ', Round(-2.6));
  WriteLn(Floor(2.9), ' ', Ceil(2.1));
  WriteLn(x > y, ' ', x < y, ' ', x = 3.5, ' ', x <> y);

  f := 1.25;
  WriteLn(f * 4.0);
  WriteLn(DoubleToStr(12.5));
  WriteLn(StrToDouble('4.5') * 2.0);
end.
