program ArithDivMod(output);
type
  Color = (Red, Green, Blue, Yellow);
  Small = -10..10;
var
  a, b: integer;
  s: Small;
  c: Color;
begin
  a := -7; b := 3;
  writeln('div=', a div b:1, ' mod=', a mod b:1);
  a := 7; b := 3;
  writeln('pos_div=', a div b:1, ' pos_mod=', a mod b:1);
  a := -6; b := 3;
  writeln('exact_div=', a div b:1, ' exact_mod=', a mod b:1);
  writeln('abs=', abs(-42):1, ' sqr=', sqr(-9):1, ' odd=', odd(7), ' ', odd(8));
  writeln('chr=', chr(65), ' ord=', ord('Z'):1);
  c := Green;
  writeln('enum=', ord(pred(c)):1, ',', ord(c):1, ',', ord(succ(c)):1);
  s := -10;
  s := s + 15;
  writeln('sub=', s:1)
end.
