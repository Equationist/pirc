{ Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
  Cross-platform portability probe for ISO 7185 Pascal (p5-pir).
  Writes 42 on full pass, or 1..8 identifying the failing sub-check. }
program PortP5(output);

type
  Rec = record
    tag:  char;
    val:  integer;
    flag: boolean;
    tail: integer
  end;

  Item = record
    k: integer;
    c: char
  end;

  ItemArr = array [0..3] of Item;

  Pair = record
    a, b: integer;
    tag:  char
  end;

var
  gTab: array [0..3] of integer;
  gAcc: integer;
  r: Rec;
  items: ItemArr;
  p: Pair;
  i, k, sw, res: integer;

procedure MutateRec(var x: Rec);
begin
  if (ord(x.tag) <> 65) or (x.val <> 1193046) or
     (not x.flag) or (x.tail <> -77777) then
    x.val := -1
  else begin
    x.tag  := chr(88);
    x.val  := x.val + 1000;
    x.flag := false;
    x.tail := x.tail - 223
  end
end;

function SumItems(var arr: ItemArr): integer;
var
  idx, total: integer;
begin
  total := 0;
  for idx := 0 to 3 do
    total := total + arr[idx].k + ord(arr[idx].c);
  SumItems := total
end;

function Sum10(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9: integer): integer;
begin
  Sum10 := a0 * 1 + a1 * 2 + a2 * 3 + a3 * 4 + a4 * 5 +
           a5 * 6 + a6 * 7 + a7 * 8 + a8 * 9 + a9 * 10
end;

function ConsumePair(vp: Pair): integer;
var
  outv: integer;
begin
  outv := vp.a + vp.b * 2 + ord(vp.tag);
  vp.a := 999;
  vp.b := -999;
  vp.tag := chr(99);
  ConsumePair := outv
end;

function RecMix(n, x: integer): integer;
var
  a, b, c, sub: integer;
begin
  if n <= 0 then
    RecMix := x
  else begin
    a := x + n * 3;
    b := x - n * 2;
    c := Sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10);
    sub := RecMix(n - 1, x + 1);
    RecMix := sub + a * 2 - b + (c + 55)
  end
end;

procedure BumpGlobal(idx, delta: integer);
begin
  gAcc := gAcc + gTab[idx] + delta;
  gTab[idx] := gTab[idx] + 1
end;

function Dispatch(v: integer): integer;
begin
  case v of
    0:  Dispatch := 3;
    1:  Dispatch := 7;
    2:  Dispatch := -5;
    5:  Dispatch := 19;
    10: Dispatch := 31;
    3, 4, 6, 7, 8, 9: Dispatch := v * 2
  end
end;

function CheckArith(nv, dv: integer): integer;
begin
  if (nv div dv <> -3) or (nv mod dv <> 3) then
    CheckArith := 0
  else
    CheckArith := 1
end;

begin
  res := 42;

  r.tag  := chr(65);
  r.val  := 1193046;
  r.flag := true;
  r.tail := -77777;
  MutateRec(r);
  if (ord(r.tag) <> 88) or (r.val <> 1194046) or r.flag or (r.tail <> -78000) then
    res := 1;

  if res = 42 then begin
    for i := 0 to 3 do begin
      items[i].k := (i + 1) * 1000;
      items[i].c := chr((i + 1) * 10)
    end;
    if SumItems(items) <> 10100 then res := 2
  end;

  if (res = 42) and (Sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10) <> -55) then
    res := 3;

  if res = 42 then begin
    p.a := 100;
    p.b := -30;
    p.tag := chr(5);
    if (ConsumePair(p) <> 45) or (p.a <> 100) or (p.b <> -30) or (ord(p.tag) <> 5) then
      res := 4
  end;

  if (res = 42) and (RecMix(5, 10) <> 195) then
    res := 5;

  if (res = 42) and (CheckArith(-17, 5) = 0) then
    res := 6;

  if res = 42 then begin
    gTab[0] := 11; gTab[1] := -22; gTab[2] := 33; gTab[3] := -44;
    gAcc := 100;
    BumpGlobal(0, 5);
    BumpGlobal(1, 10);
    BumpGlobal(3, 44);
    if (gAcc <> 104) or (gTab[0] + gTab[1] + gTab[2] + gTab[3] <> -19) then
      res := 7
  end;

  if res = 42 then begin
    sw := 0;
    for k := 0 to 10 do
      sw := sw + Dispatch(k);
    if sw <> 129 then res := 8
  end;

  write(res)
end.
