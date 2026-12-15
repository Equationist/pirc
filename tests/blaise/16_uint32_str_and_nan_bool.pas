program TestUInt32StrAndNaNBool;

var
  u0, u1, u2, u3, u4: UInt32;
  z64, nan64, pos64: Float64;
  z32, nan32, pos32: Float32;
begin
  u0 := 0;
  u1 := 2147483647;
  u2 := 2147483648;
  u3 := 3000000000;
  u4 := 4294967295;
  WriteLn('u32=', IntToStr(u0), ',', IntToStr(u1), ',', IntToStr(u2), ',', IntToStr(u3), ',', IntToStr(u4));

  z64 := 0.0;
  nan64 := z64 / z64;
  pos64 := 1.5;
  WriteLn('n64=', (z64 <> 0.0), ',', (pos64 <> 0.0), ',', (nan64 <> 0.0), ',', (nan64 = nan64), ',', (nan64 <> nan64));

  z32 := 0.0;
  nan32 := z32 / z32;
  pos32 := -2.5;
  WriteLn('n32=', (z32 <> 0.0), ',', (pos32 <> 0.0), ',', (nan32 <> 0.0), ',', (nan32 = nan32), ',', (nan32 <> nan32));
end.
