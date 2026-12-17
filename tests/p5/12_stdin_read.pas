program StdinReadRegressions(input, output);
type
  Sub100 = 0..100;
var
  a: array [1..4] of Sub100;
  r: real;
begin
  a[1] := 99;
  a[2] := 42;
  a[3] := 43;
  a[4] := 44;
  readln(a[1]);
  readln(r);
  writeln(a[1]:1, ' ', a[2]:1, ' ', a[3]:1, ' ', a[4]:1);
  writeln(r:1:1)
end.
