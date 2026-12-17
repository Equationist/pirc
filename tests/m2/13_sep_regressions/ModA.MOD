IMPLEMENTATION MODULE ModA;
  FROM Storage IMPORT ALLOCATE;
  FROM SYSTEM IMPORT TSIZE;

  PROCEDURE MakeCardPtr(v: CARDINAL): CardPtr;
    VAR p: CardPtr;
  BEGIN
    ALLOCATE(p, TSIZE(CARDINAL));
    p^ := v;
    RETURN p
  END MakeCardPtr;

  PROCEDURE BumpCard(VAR c: CARDINAL);
  BEGIN
    INC(c, 5);
  END BumpCard;

  PROCEDURE SumGrid(VAR g: Grid): INTEGER;
    VAR i, j: Idx; s: INTEGER;
  BEGIN
    s := 0;
    FOR i := 0 TO 3 DO
      FOR j := 0 TO 3 DO
        s := s + g[i, j];
      END;
    END;
    RETURN s
  END SumGrid;

END ModA.
