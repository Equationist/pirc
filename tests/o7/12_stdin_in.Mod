MODULE Test12;
(* Runtime stdin tests: In.Line blank lines + In.Int overflow rejection *)
  IMPORT Args, In, Out;

  VAR
    mode, line: ARRAY 32 OF CHAR;
    n, x: INTEGER;

BEGIN
  IF (Args.Count() >= 2) & Args.Get(1, mode) THEN
    IF mode = "lines" THEN
      n := 0;
      In.Line(line);
      WHILE In.Done DO
        INC(n);
        Out.Int(n, 0); Out.Char(":"); Out.Char("["); Out.String(line); Out.Char("]"); Out.Ln;
        In.Line(line)
      END ;
      Out.String("count="); Out.Int(n, 0); Out.Ln
    ELSIF mode = "intovf" THEN
      x := 12345;
      In.Int(x);
      IF In.Done THEN Out.String("ovf=bad")
      ELSE Out.String("ovf=rejected")
      END ;
      Out.Ln
    ELSIF mode = "intmin" THEN
      In.Int(x);
      IF In.Done & (x = -2147483647 - 1) THEN Out.String("intmin=ok")
      ELSE Out.String("intmin=bad")
      END ;
      Out.Ln
    END
  END
END Test12.
