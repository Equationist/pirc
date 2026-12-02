program TestEnumsAndSets;

type
  TColor = (cRed, cGreen, cBlue, cYellow);
  TColorSet = set of TColor;
  TCode = (cdIdle = 10, cdRun = 20, cdDone = 30);
  TByteSet = set of Byte;

var
  s1, s2, u, inter, diff: TColorSet;
  c: TColor;
  cnt: Int32;
  bs1, bs2, bsu: TByteSet;
  b: Byte;
begin
  s1 := [cRed, cBlue];
  s2 := [cBlue, cYellow];
  u := s1 + s2;
  inter := s1 * s2;
  diff := s1 - s2;
  WriteLn('in=', (cRed in s1), ',', (cGreen in s1), ',', (cBlue in inter), ',', (cBlue in diff));
  WriteLn('sub=', (inter <= s1), ',', (u >= s1), ',', (s1 = [cBlue, cRed]));

  Include(s1, cGreen);
  Exclude(s1, cRed);
  cnt := 0;
  for c in s1 do
    cnt := cnt + Ord(c) + 1;
  WriteLn('forin-small=', cnt);
  WriteLn('enum-ord=', Ord(cdIdle), ',', Ord(cdRun), ',', Ord(cdDone));

  { Jumbo set (>64 elements: set of Byte = 256 bits) }
  bs1 := [1, 70, 200];
  bs2 := [70, 250];
  bsu := bs1 + bs2;
  WriteLn('jumbo-in=', (1 in bsu), ',', (70 in bsu), ',', (200 in bsu), ',', (250 in bsu), ',', (100 in bsu));
  Include(bs1, 150);
  Exclude(bs1, 1);
  cnt := 0;
  for b in bs1 do
    cnt := cnt + b;
  WriteLn('jumbo-sum=', cnt);
end.
