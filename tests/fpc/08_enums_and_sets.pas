program t08_enums_and_sets;
{$mode objfpc}
{$H+}

type
  TColor = (cRed, cGreen, cBlue, cYellow);
  TColors = set of TColor;
  TCharSet = set of Char;

var
  c: TColor;
  s1, s2, s3: TColors;
  cs1, cs2, cs3: TCharSet;
  n: LongInt;
begin
  c := cGreen;
  WriteLn(Ord(c), ' ', Ord(Succ(c)), ' ', Ord(Pred(c)), ' ', Ord(Low(TColor)), ' ', Ord(High(TColor)));

  s1 := [cRed, cBlue];
  Include(s1, cYellow);
  Exclude(s1, cRed);
  s2 := [cGreen, cBlue];

  if cBlue in s1 then WriteLn('blue_in') else WriteLn('no');
  if cRed in s1 then WriteLn('red_in') else WriteLn('red_out');

  s3 := s1 + s2;
  WriteLn(Ord(cGreen in s3), ' ', Ord(cYellow in s3));
  s3 := s1 * s2;
  WriteLn(Ord(cBlue in s3), ' ', Ord(cYellow in s3));
  s3 := s1 - s2;
  WriteLn(Ord(cYellow in s3), ' ', Ord(cBlue in s3));
  s3 := s1 >< s2;
  WriteLn(Ord(cGreen in s3), ' ', Ord(cBlue in s3), ' ', Ord(cYellow in s3));
  WriteLn(Ord(s1 = s1), ' ', Ord([cBlue] <= s1));

  { Out-of-range ordinal against small set must be False (no shift-wrap bug) }
  n := 65;
  if n in [1..18] then WriteLn('WRAP_BUG') else WriteLn('range_ok');

  { Jumbo 256-bit set of Char }
  cs1 := ['a'..'f', '0'..'9'];
  Include(cs1, 'Z');
  Exclude(cs1, 'c');
  cs2 := ['d'..'z', 'Z'];
  cs3 := cs1 * cs2;
  WriteLn(Ord('a' in cs1), ' ', Ord('c' in cs1), ' ', Ord('Z' in cs3), ' ', Ord('e' in cs3), ' ', Ord('a' in cs3));
  cs3 := cs1 - cs2;
  WriteLn(Ord('a' in cs3), ' ', Ord('9' in cs3), ' ', Ord('Z' in cs3));
  WriteLn(Ord(['d', 'e', 'f'] <= cs1));
end.
