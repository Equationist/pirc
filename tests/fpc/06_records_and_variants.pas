program t06_records_and_variants;
{$mode objfpc}
{$H+}

type
  TPoint = record
    x, y: LongInt;
  end;

  TRect = record
    tl, br: TPoint;
  end;

  TPackedRec = packed record
    tag: Byte;
    val: Word;
    flag: Byte;
  end;

  TVariantRec = record
    kind: LongInt;
    case Integer of
      0: (i: LongInt);
      1: (b0, b1, b2, b3: Byte);
  end;

procedure MovePoint(var p: TPoint; dx, dy: LongInt);
begin
  p.x := p.x + dx;
  p.y := p.y + dy;
end;

function PointSum(p: TPoint): LongInt;
begin
  p.x := p.x + 100; { by-value copy must not mutate caller }
  Result := p.x + p.y;
end;

var
  r: TRect;
  pr: TPackedRec;
  vr: TVariantRec;
begin
  r.tl.x := 10; r.tl.y := 20;
  r.br.x := 40; r.br.y := 60;
  WriteLn(PointSum(r.tl));
  WriteLn(r.tl.x, ' ', r.tl.y);
  MovePoint(r.tl, 5, -3);
  with r do
    WriteLn(tl.x, ' ', tl.y, ' ', br.x - tl.x, ' ', br.y - tl.y);

  pr.tag := 7;
  pr.val := 513;
  pr.flag := 1;
  WriteLn(SizeOf(pr), ' ', pr.tag, ' ', pr.val, ' ', pr.flag);

  vr.kind := 1;
  vr.i := $04030201;
  WriteLn(vr.b0, ' ', vr.b1, ' ', vr.b2, ' ', vr.b3);
end.
