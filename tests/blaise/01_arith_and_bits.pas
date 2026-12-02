program TestArithAndBits;

var
  a: Int32;
  b: Int32;
  c64: Int64;
  u64: UInt64;
  b8: Byte;
  s8: Int8;
  w16: UInt16;
  i16: Int16;
begin
  a := 42;
  b := -17;
  WriteLn(a + b);
  WriteLn(a - b);
  WriteLn(a * b);
  WriteLn(a div 5);
  WriteLn(a mod 5);
  WriteLn(-b);
  WriteLn(Abs(b));

  Inc(a);
  WriteLn(a);
  Inc(a, 7);
  WriteLn(a);
  Dec(a, 10);
  WriteLn(a);

  WriteLn((a and 15), ' ', (a or 64), ' ', (a xor 255));
  WriteLn((1 shl 10), ' ', (1024 shr 3));

  c64 := 1000000000;
  c64 := c64 * 1000 + 7;
  WriteLn(c64);

  u64 := 18000000000000000000;
  WriteLn(u64);

  b8 := 200;
  s8 := -50;
  w16 := 60000;
  i16 := -12345;
  WriteLn(b8, ' ', s8, ' ', w16, ' ', i16);
  WriteLn(SizeOf(Int8), ' ', SizeOf(Int16), ' ', SizeOf(Int32), ' ', SizeOf(Int64));
  WriteLn(Low(Int8), ' ', High(Int8), ' ', Low(Byte), ' ', High(Byte));
end.
