program Sets256(output);
type
  ByteSet = set of 0..255;
  CharSet = set of char;
var
  a, b, u, inter, diff: ByteSet;
  cs: CharSet;
  i, cnt: integer;
  ch: char;
begin
  a := [0, 1, 63, 64, 127, 128, 200..205, 255];
  b := [1, 64, 128, 202..207, 255];
  u := a + b;
  inter := a * b;
  diff := a - b;

  cnt := 0;
  for i := 0 to 255 do if i in u then cnt := cnt + 1;
  writeln('union_cnt=', cnt:1);

  cnt := 0;
  for i := 0 to 255 do if i in inter then cnt := cnt + 1;
  writeln('inter_cnt=', cnt:1);

  cnt := 0;
  for i := 0 to 255 do if i in diff then cnt := cnt + 1;
  writeln('diff_cnt=', cnt:1);

  writeln('rel=', (inter <= a), ',', (u >= b), ',', (a = b), ',', (a <> b));
  writeln('mem=', (203 in inter), ',', (206 in diff), ',', (255 in u));

  cs := ['a'..'z'] - ['a', 'e', 'i', 'o', 'u'];
  cnt := 0;
  for ch := 'a' to 'z' do if ch in cs then cnt := cnt + 1;
  writeln('consonants=', cnt:1)
end.
