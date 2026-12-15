MODULE Test02;
  IMPORT Out;

  VAR
    i, sum, x, y, sc, hits: INTEGER;
    ch: CHAR;

  PROCEDURE SideEffect(ret: BOOLEAN): BOOLEAN;
  BEGIN INC(sc); RETURN ret
  END SideEffect;

  PROCEDURE Classify(n: INTEGER): INTEGER;
    VAR res: INTEGER;
  BEGIN
    CASE n OF
      0: res := 100
    | 1, 2: res := 200
    | 3..5: res := 300
    | 10: res := 900
    ELSE res := -1
    END ;
    RETURN res
  END Classify;

BEGIN
  (* FOR ascending and descending *)
  sum := 0;
  FOR i := 1 TO 10 DO sum := sum + i END ;
  Out.String("for_up="); Out.Int(sum, 0); Out.Ln;

  sum := 0;
  FOR i := 10 TO 2 BY -2 DO sum := sum + i END ;
  Out.String("for_down="); Out.Int(sum, 0); Out.Ln;

  (* Oberon-07 multi-branch WHILE ... ELSIF ... END (Euclid GCD) *)
  x := 1071; y := 462;
  WHILE x > y DO x := x - y
  ELSIF y > x DO y := y - x
  END ;
  Out.String("gcd="); Out.Int(x, 0); Out.Ln;

  (* REPEAT ... UNTIL *)
  i := 0; sum := 1;
  REPEAT sum := sum * 2; INC(i) UNTIL i = 8;
  Out.String("repeat="); Out.Int(sum, 0); Out.Ln;

  (* Numeric & Char CASE *)
  sum := Classify(0) + Classify(2) + Classify(4) + Classify(10) + Classify(99);
  Out.String("case="); Out.Int(sum, 0);
  ch := "m";
  hits := 0;
  CASE ch OF
    "a".."z": hits := 1
  | "A".."Z": hits := 2
  ELSE hits := 0
  END ;
  Out.String(" chcase="); Out.Int(hits, 0); Out.Ln;

  (* Short-circuit & and OR *)
  sc := 0;
  IF (1 = 2) & SideEffect(TRUE) THEN Out.String("bad") END ;
  IF sc = 0 THEN Out.String("sc_and=ok") ELSE Out.String("sc_and=bad") END ;
  IF (1 = 1) OR SideEffect(FALSE) THEN END ;
  IF sc = 0 THEN Out.String(" sc_or=ok") ELSE Out.String(" sc_or=bad") END ;
  Out.Ln
END Test02.
