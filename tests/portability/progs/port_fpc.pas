{ Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
  Cross-platform portability probe for FreePascal (fpc-pir).
  Returns 42 on full pass, or 1..8 identifying the failing sub-check. }
program port_fpc;
{$mode objfpc}

type
  TRec = record
    tag: ShortInt;
    val: LongInt;
    half: SmallInt;
    flag: Byte;
    tail: LongInt;
  end;

  TItem = record
    k: LongInt;
    c: ShortInt;
  end;

  TItemArr = array[0..3] of TItem;

  TPair = record
    a: LongInt;
    b: LongInt;
    tag: ShortInt;
  end;

var
  g_tab: array[0..3] of LongInt = (11, -22, 33, -44);
  g_acc: LongInt = 100;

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

function SumItems(var arr: TItemArr): LongInt;
var
  i, total: LongInt;
begin
  total := 0;
  for i := 0 to 3 do
    total := total + arr[i].k + LongInt(arr[i].c);
  Result := total;
end;

function Sum10(a0: ShortInt; a1: LongInt; a2: SmallInt; a3: LongInt; a4: ShortInt;
               a5: LongInt; a6: SmallInt; a7: LongInt; a8: ShortInt; a9: LongInt): LongInt;
begin
  Result := LongInt(a0) * 1 + a1 * 2 + LongInt(a2) * 3 + a3 * 4 + LongInt(a4) * 5 +
            a5 * 6 + LongInt(a6) * 7 + a7 * 8 + LongInt(a8) * 9 + a9 * 10;
end;

function TransformPair(p: TPair): TPair;
begin
  Result.a := p.a + 10;
  Result.b := p.b - 5;
  Result.tag := p.tag + 1;
  p.a := 999;
  p.b := -999;
  p.tag := 99;
end;

function RecMix(n, x: LongInt): LongInt;
var
  a, b, c, sub: LongInt;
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

procedure BumpGlobal(idx, delta: LongInt);
begin
  g_acc := g_acc + g_tab[idx] + delta;
  g_tab[idx] := g_tab[idx] + 1;
end;

function Dispatch(k: LongInt): LongInt;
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

function CheckWidening(sb: ShortInt; ub: Byte; sh: SmallInt; uh: Word;
                       nv, dv: LongInt; uv: LongWord): LongInt;
begin
  if LongInt(sb) + LongInt(ub) <> 245 then Exit(0);
  if LongInt(sh) + LongInt(uh) <> 39700 then Exit(0);
  if ((nv div dv) <> -3) or ((nv mod dv) <> -2) then Exit(0);
  if (((uv shr 8) and 255) <> 86) then Exit(0);
  Result := 1;
end;

function PortTest: LongInt;
var
  r: TRec;
  items: TItemArr;
  p, q: TPair;
  i, k, sw: LongInt;
begin
  r.tag := -17;
  r.val := 1193046;
  r.half := -321;
  r.flag := 99;
  r.tail := -77777;
  MutateRec(r);
  if (r.tag <> 23) or (r.val <> 1194046) or (r.half <> 456) or
     (r.flag <> 7) or (r.tail <> -78000) then Exit(1);

  for i := 0 to 3 do
  begin
    items[i].k := (i + 1) * 1000;
    items[i].c := ShortInt((i + 1) * 10);
  end;
  if SumItems(items) <> 10100 then Exit(2);

  if Sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10) <> -55 then Exit(3);

  p.a := 100;
  p.b := -30;
  p.tag := 5;
  q := TransformPair(p);
  if (q.a <> 110) or (q.b <> -35) or (q.tag <> 6) or
     (p.a <> 100) or (p.b <> -30) or (p.tag <> 5) then Exit(4);

  if RecMix(5, 10) <> 195 then Exit(5);

  if CheckWidening(-5, 250, -300, 40000, -17, 5, $12345678) = 0 then Exit(6);

  BumpGlobal(0, 5);
  BumpGlobal(1, 10);
  BumpGlobal(3, 44);
  if (g_acc <> 104) or (g_tab[0] + g_tab[1] + g_tab[2] + g_tab[3] <> -19) then Exit(7);

  sw := 0;
  for k := 0 to 10 do
    sw := sw + Dispatch(k);
  if sw <> 129 then Exit(8);

  Result := 42;
end;

begin
  ExitCode := PortTest;
end.
