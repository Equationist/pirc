program RealsMath(output);
var
  x, y, pi: real;
begin
  pi := 4.0 * arctan(1.0);
  writeln('pi=', pi:8:5);
  x := sin(pi / 6.0);
  y := cos(pi / 3.0);
  writeln('trig=', x:6:3, ',', y:6:3);
  writeln('sqrt=', sqrt(2.0):7:4, ' exp_ln=', exp(ln(5.0)):6:3);
  writeln('trunc=', trunc(3.9):1, ',', trunc(-3.9):1);
  writeln('round=', round(3.6):1, ',', round(-3.6):1);
  writeln('abs_sqr=', abs(-2.5):4:1, ',', sqr(1.5):4:2)
end.
