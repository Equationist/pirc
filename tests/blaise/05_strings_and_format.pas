program TestStringsAndFormat;

var
  a, b, c, d: string;
  sum: Int32;
  ch: Byte;
begin
  a := 'Hello';
  b := 'Blaise';
  c := a + ', ' + b + '!';
  WriteLn(c);
  WriteLn('len=', Length(c));
  WriteLn('copy=', Copy(c, 7, 6));
  WriteLn('pos=', Pos('Blaise', c), ',', Pos('xyz', c));
  WriteLn('upper=', UpperCase(a));
  WriteLn('lower=', LowerCase(b));
  WriteLn('trim=[', Trim('  hi there  '), ']');
  WriteLn('same=', SameText('Hello', 'HELLO'), ',', (a = 'Hello'), ',', (a < b));
  WriteLn('conv=', IntToStr(-1234), ',', StrToInt('5678') + 2);
  WriteLn('ord=', OrdAt(a, 0), ',', Chr(65));
  WriteLn('fmt=', Format('%s=%d (%.2f)', ['val', 42, 3.14159]));

  d := 'abcdef';
  Delete(d, 2, 2);
  WriteLn('del=', d);

  sum := 0;
  for ch in a do
    sum := sum + ch;
  WriteLn('bytesum=', sum);
end.
