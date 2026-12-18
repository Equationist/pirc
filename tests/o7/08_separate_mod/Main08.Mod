MODULE Main08;
  IMPORT Out, Shapes, Circles;

  VAR
    s: Shapes.Shape;
    c: Circles.Circle;
    initCnt: INTEGER;
BEGIN
  initCnt := Shapes.count;
  c := Circles.Make(7, 4);
  s := c;
  ASSERT(s IS Circles.Circle);
  Out.String("init="); Out.Int(initCnt, 0);
  Out.String(" id="); Out.Int(s.id, 0);
  Out.String(" area="); Out.Int(Circles.Area3(s), 0);
  Out.String(" count="); Out.Int(Shapes.count, 0);
  Out.Ln
END Main08.
