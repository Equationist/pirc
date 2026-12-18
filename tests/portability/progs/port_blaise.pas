{ Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
  Cross-platform portability probe for Blaise / Object Pascal (blaise-pir).
  Returns 42 on full pass, or 1..8 identifying the failing sub-check. }
unit port_bl;

interface

function port_test(): Int32;

implementation

type
  TRec = record
    tag: Int8;
    val: Int32;
    half: Int16;
    flag: UInt8;
    tail: Int32;
  end;

  TItem = record
    k: Int32;
    c: Int8;
  end;

  TItemArr = array[0..3] of TItem;

  TPair = record
    a: Int32;
    b: Int32;
    tag: Int8;
  end;

var
  g_tab: array[0..3] of Int32;
  g_acc: Int32;

procedure MutateRec(var p: TRec);
begin
  if (p.tag <> -17) or (p.val <> 1193046) or (p.half <> -321) or
     (p.flag <> 99) or (p.tail <> -77777) then
  begin
    p.val := -1;
    Exit;
  end;
  p.tag := 23;
  p.val := p.val + 1000;
  p.half := 456;
  p.flag := 7;
  p.tail := p.tail - 223;
end;

function SumItems(var arr: TItemArr): Int32;
var
  i, total: Int32;
begin
  total := 0;
  for i := 0 to 3 do
    total := total + arr[i].k + Int32(arr[i].c);
  Result := total;
end;

function Sum10(a0: Int8; a1: Int32; a2: Int16; a3: Int32; a4: Int8;
               a5: Int32; a6: Int16; a7: Int32; a8: Int8; a9: Int32): Int32;
begin
  Result := Int32(a0) * 1 + a1 * 2 + Int32(a2) * 3 + a3 * 4 + Int32(a4) * 5 +
            a5 * 6 + Int32(a6) * 7 + a7 * 8 + Int32(a8) * 9 + a9 * 10;
end;

function TransformPair(p: TPair): TPair;
var
  outp: TPair;
begin
  outp.a := p.a + 10;
  outp.b := p.b - 5;
  outp.tag := p.tag + 1;
  p.a := 999;
  p.b := -999;
  p.tag := 99;
  Result := outp;
end;

function RecMix(n, x: Int32): Int32;
var
  a, b, c, sub: Int32;
begin
  if n <= 0 then
  begin
    Result := x;
    Exit;
  end;
  a := x + n * 3;
  b := x - n * 2;
  c := Sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10);
  sub := RecMix(n - 1, x + 1);
  Result := sub + a * 2 - b + (c + 55);
end;

procedure BumpGlobal(idx, delta: Int32);
begin
  g_acc := g_acc + g_tab[idx] + delta;
  g_tab[idx] := g_tab[idx] + 1;
end;

function Dispatch(k: Int32): Int32;
begin
  case k of
    0:  Result := 3;
    1:  Result := 7;
    2:  Result := -5;
    5:  Result := 19;
    10: Result := 31;
  else
    Result := k * 2;
  end;
end;

function CheckWidening(sb: Int8; ub: UInt8; sh: Int16; uh: UInt16;
                       nv, dv: Int32; uv: UInt32): Int32;
begin
  if Int32(sb) + Int32(ub) <> 245 then begin Result := 0; Exit; end;
  if Int32(sh) + Int32(uh) <> 39700 then begin Result := 0; Exit; end;
  if ((nv div dv) <> -3) or ((nv mod dv) <> -2) then begin Result := 0; Exit; end;
  if (((uv shr 8) and 255) <> 86) then begin Result := 0; Exit; end;
  Result := 1;
end;

function port_test(): Int32;
var
  r: TRec;
  items: TItemArr;
  p, q: TPair;
  i, k, sw: Int32;
begin
  r.tag := -17;
  r.val := 1193046;
  r.half := -321;
  r.flag := 99;
  r.tail := -77777;
  MutateRec(r);
  if (r.tag <> 23) or (r.val <> 1194046) or (r.half <> 456) or
     (r.flag <> 7) or (r.tail <> -78000) then
  begin
    Result := 1;
    Exit;
  end;

  for i := 0 to 3 do
  begin
    items[i].k := (i + 1) * 1000;
    items[i].c := Int8((i + 1) * 10);
  end;
  if SumItems(items) <> 10100 then
  begin
    Result := 2;
    Exit;
  end;

  if Sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10) <> -55 then
  begin
    Result := 3;
    Exit;
  end;

  p.a := 100;
  p.b := -30;
  p.tag := 5;
  q := TransformPair(p);
  if (q.a <> 110) or (q.b <> -35) or (q.tag <> 6) or
     (p.a <> 100) or (p.b <> -30) or (p.tag <> 5) then
  begin
    Result := 4;
    Exit;
  end;

  if RecMix(5, 10) <> 195 then
  begin
    Result := 5;
    Exit;
  end;

  if CheckWidening(-5, 250, -300, 40000, -17, 5, $12345678) = 0 then
  begin
    Result := 6;
    Exit;
  end;

  g_tab[0] := 11; g_tab[1] := -22; g_tab[2] := 33; g_tab[3] := -44;
  g_acc := 100;
  BumpGlobal(0, 5);
  BumpGlobal(1, 10);
  BumpGlobal(3, 44);
  if (g_acc <> 104) or (g_tab[0] + g_tab[1] + g_tab[2] + g_tab[3] <> -19) then
  begin
    Result := 7;
    Exit;
  end;

  sw := 0;
  for k := 0 to 10 do
    sw := sw + Dispatch(k);
  if sw <> 129 then
  begin
    Result := 8;
    Exit;
  end;

  Result := 42;
end;

end.
