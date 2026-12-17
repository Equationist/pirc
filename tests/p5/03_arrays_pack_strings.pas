program ArraysPackStrings(output);
type
  Str8 = packed array [1..8] of char;
  Unpk8 = array [1..12] of char;
var
  mat: array [-1..1, 1..3] of integer;
  freq: array ['a'..'e'] of integer;
  s1, s2: Str8;
  u: Unpk8;
  i, j, sum: integer;
  ch: char;
begin
  sum := 0;
  for i := -1 to 1 do
    for j := 1 to 3 do begin
      mat[i, j] := (i + 2) * 10 + j;
      sum := sum + mat[i, j]
    end;
  writeln('mat_sum=', sum:1);

  for ch := 'a' to 'e' do freq[ch] := ord(ch) - ord('a') + 1;
  writeln('char_arr=', freq['a']:1, ',', freq['c']:1, ',', freq['e']:1);

  s1 := 'PascalP5';
  s2 := 'PascalP4';
  writeln('str=', s1, ' cmp=', (s1 > s2), ',', (s1 = s2), ',', (s2 < s1));

  for i := 1 to 12 do u[i] := '.';
  unpack(s1, u, 3);
  write('unpack=');
  for i := 1 to 12 do write(u[i]);
  writeln;

  u[5] := 'X'; u[6] := 'Y';
  pack(u, 3, s2);
  writeln('pack=', s2)
end.
