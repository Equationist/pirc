program interp_regressions;
{$mode objfpc}
{$IMPLICITEXCEPTIONS OFF}

function c_printf(fmt: PChar): LongInt; cdecl; varargs; external 'c' name 'printf';

type
  TBox = class
  public
    Val: LongInt;
    constructor Create(v: LongInt);
  end;

constructor TBox.Create(v: LongInt);
begin
  Val := v;
end;

var
  s1, s2, s3: ShortString;
  ba: array of Byte;
  la: array of LongInt;
  b: TBox;
  i, sumB, sumL: LongInt;
begin
  { 1. Duplicate .proc extern @printf dedup under --interp }
  c_printf('interp_printf:%d'#10, LongInt(123));

  { 2. ShortString concat clamping to 255 under --interp }
  s1 := '';
  for i := 1 to 150 do s1 := s1 + 'A';
  s2 := '';
  for i := 1 to 150 do s2 := s2 + 'B';
  s3 := s1 + s2;
  WriteLn('sstr_clamp:', Length(s3), ' ', s3[1], ' ', s3[150], ' ', s3[151], ' ', s3[255]);

  { 3. Non-8-byte dynarray SetLength reading elSize from RTTI under --interp }
  SetLength(ba, 5);
  for i := 0 to 4 do ba[i] := Byte(i + 10);
  sumB := 0;
  for i := 0 to 4 do sumB := sumB + ba[i];

  SetLength(la, 4);
  for i := 0 to 3 do la[i] := (i + 1) * 100;
  sumL := 0;
  for i := 0 to 3 do sumL := sumL + la[i];
  WriteLn('dynarr:', Length(ba), ' ', sumB, ' ', Length(la), ' ', sumL);

  { 4. Class allocation (@fpc_pir_obj_alloc_fpc alias) under --interp }
  b := TBox.Create(77);
  WriteLn('obj:', b.Val);
end.
