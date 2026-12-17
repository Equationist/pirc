program t14_c_extern_varargs;
{$mode objfpc}
{$H+}

function c_snprintf(buf: PAnsiChar; sz: SizeUInt; fmt: PAnsiChar): LongInt; cdecl; varargs; external 'c' name 'snprintf';
function c_strlen(s: PAnsiChar): SizeUInt; cdecl; external 'c' name 'strlen';

var
  buf: array[0..63] of AnsiChar;
  n: LongInt;
begin
  n := c_snprintf(@buf[0], SizeOf(buf), PAnsiChar('%s:%d:%ld'), PAnsiChar('fpc'), LongInt(324), Int64(999999));
  WriteLn(n);
  WriteLn(c_strlen(@buf[0]));
  WriteLn(PAnsiChar(@buf[0]));
end.
