program RecordsVariantsWith(output);
type
  Kind = (KInt, KPair, KNode);
  NodePtr = ^Node;
  Node = record
    id: integer;
    case tag: Kind of
      KInt:  (ival: integer);
      KPair: (a, b: integer);
      KNode: (next: NodePtr; weight: integer)
  end;
  Outer = record
    scale: integer;
    n: Node
  end;
var
  p1, p2, p3: NodePtr;
  o: Outer;
  total: integer;
begin
  new(p1, KInt);
  p1^.id := 1; p1^.tag := KInt; p1^.ival := 42;

  new(p2, KPair);
  with p2^ do begin
    id := 2; tag := KPair; a := 10; b := 25
  end;

  new(p3);
  p3^.id := 3; p3^.tag := KNode; p3^.next := p1; p3^.weight := 7;

  o.scale := 3;
  o.n.id := 4; o.n.tag := KPair; o.n.a := 5; o.n.b := 6;

  with o, n do
    total := scale * (a + b);

  writeln('p1=', p1^.ival:1, ' p2=', (p2^.a + p2^.b):1);
  writeln('p3=', p3^.next^.ival:1, ',', p3^.weight:1);
  writeln('with=', total:1);

  dispose(p3);
  dispose(p2, KPair);
  dispose(p1, KInt);
  writeln('disposed=ok')
end.
