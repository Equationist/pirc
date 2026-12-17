program RuntimeTrap(output);
type
  Ten = 1..10;
var
  x: Ten;
  i: integer;
begin
  i := 15;
  x := i;
  writeln('escaped=', x:1)
end.
