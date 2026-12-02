program TestPointersAndCABI;

function c_strlen(S: PChar): Int64; external 'c' name 'strlen';
function c_snprintf(Buf: PChar; Cap: Int64; Fmt: PChar): Int32; external 'c' name 'snprintf'; varargs;

var
  x: Int32;
  px: ^Int32;
  arr: array[0..3] of Int32;
  p: ^Int32;
  buf: Pointer;
  b: ^Byte;
  s: string;
begin
  x := 10;
  px := @x;
  px^ := 77;
  WriteLn('deref=', x, ',', px^);

  arr[0] := 5; arr[1] := 15; arr[2] := 25; arr[3] := 35;
  p := @arr[0];
  p := p + 2;
  WriteLn('ptrarith=', p^);

  buf := GetMem(64);
  ZeroMem(buf, 64);
  c_snprintf(PChar(buf), 64, PChar('hi %d %s'), 42, PChar('C'));
  s := string(PChar(buf));
  WriteLn('cabi=', s, ' len=', c_strlen(PChar(buf)));

  b := Pointer(buf);
  WriteLn('bytes=', b^, ',', (b + 1)^);
  FreeMem(buf);
end.
