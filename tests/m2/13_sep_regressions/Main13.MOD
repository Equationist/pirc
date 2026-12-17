MODULE Main13;
  (* Arena UAF reproducer: ModB imports ModA.Color, then Main13 imports ModB, ModA *)
  IMPORT ModB, ModA, ModC;
  FROM InOut IMPORT WriteString, WriteInt, WriteLn;

  VAR
    p: ModA.CardPtr;
    g: ModA.Grid;
    i, j: ModA.Idx;
    c: ModA.Color;
BEGIN
  c := ModA.Blue;
  p := ModA.MakeCardPtr(100);
  ModA.BumpCard(p^);

  FOR i := 0 TO 3 DO
    FOR j := 0 TO 3 DO
      g[i, j] := i + j;
    END;
  END;

  WriteString("color="); WriteInt(ModB.ColorOrd(c), 0);
  WriteString(" card="); WriteInt(p^, 0);
  WriteString(" grid="); WriteInt(ModA.SumGrid(g), 0);
  WriteString(" modc="); WriteInt(ModC.Check(), 0);
  WriteLn;
END Main13.
