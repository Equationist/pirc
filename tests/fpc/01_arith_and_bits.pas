program t01_arith_and_bits;
{$mode objfpc}
{$H+}

var
  a, b: LongInt;
  u1, u2: QWord;
  i8: ShortInt;
  u8: Byte;
  i16: SmallInt;
  u16: Word;
  i64: Int64;
begin
  a := 100;
  b := 7;
  WriteLn(a + b);
  WriteLn(a - b);
  WriteLn(a * b);
  WriteLn(a div b);
  WriteLn(a mod b);
  WriteLn(-a div b);
  WriteLn(-a mod b);

  i8 := -42;
  u8 := 200;
  i16 := -1000;
  u16 := 50000;
  i64 := Int64(1000000) * Int64(1000000);
  WriteLn(i8);
  WriteLn(u8);
  WriteLn(i16);
  WriteLn(u16);
  WriteLn(i64);

  u1 := $F0F000FF;
  u2 := $0FF0FF00;
  WriteLn(u1 and u2);
  WriteLn(u1 or u2);
  WriteLn(u1 xor u2);
  WriteLn(QWord(1) shl 20);
  WriteLn(QWord(1024) shr 3);
  WriteLn(SarLongint(-16, 2));
  WriteLn(RolDWord($80000001, 1));
  WriteLn(RorDWord($80000001, 1));
  WriteLn(BsfDWord($00100000));
  WriteLn(BsrDWord($00100000));
  WriteLn(PopCnt(DWord($0F0F00FF)));
  WriteLn(SwapEndian(Word($1234)));
end.
