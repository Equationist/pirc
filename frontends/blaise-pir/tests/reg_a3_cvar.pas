program reg_a3_cvar;

function snprintf(ABuf: PChar; ASize: Int64; AFmt: PChar): Int32; cdecl; external; varargs;

var
  Buf: array[0..127] of UInt8;
  B: UInt8;
  I8: Int8;
  S16: Int16;
  W16: UInt16;
  Flag: Boolean;
  F32: Float32;
  F64: Float64;
  N: Int32;
begin
  B := 200;
  I8 := -12;
  S16 := -300;
  W16 := 50000;
  Flag := True;
  F32 := 1.5;
  F64 := 2.5;
  N := snprintf(PChar(@Buf[0]), 128, PChar('%u %d %d %u %d %.1f %.1f'),
                B, I8, S16, W16, Flag, Float64(F32), F64);
  WriteLn('n=', N);
  WriteLn('out=', string(PChar(@Buf[0])));
end.
