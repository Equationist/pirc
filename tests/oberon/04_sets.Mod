MODULE Test04;
  IMPORT Out;

  VAR
    a, b, u, inter, diff, sym, comp: SET;
    i, cnt: INTEGER;

  PROCEDURE CountBits(s: SET): INTEGER;
    VAR k, n: INTEGER;
  BEGIN n := 0;
    FOR k := 0 TO 31 DO
      IF k IN s THEN INC(n) END
    END ;
    RETURN n
  END CountBits;

BEGIN
  a := {0, 2, 4, 6..8};   (* 6 elements: 0,2,4,6,7,8 *)
  b := {2, 3, 6, 31};     (* 4 elements: 2,3,6,31 *)
  u := a + b;             (* 8 elements *)
  inter := a * b;         (* 2 elements: 2,6 *)
  diff := a - b;          (* 4 elements: 0,4,7,8 *)
  sym := a / b;           (* 6 elements: 0,3,4,7,8,31 *)

  Out.String("u="); Out.Int(CountBits(u), 0);
  Out.String(" i="); Out.Int(CountBits(inter), 0);
  Out.String(" d="); Out.Int(CountBits(diff), 0);
  Out.String(" s="); Out.Int(CountBits(sym), 0); Out.Ln;

  comp := -a;
  Out.String("comp="); Out.Int(CountBits(comp), 0); Out.Ln;

  INCL(b, 15);
  EXCL(b, 3);
  IF (15 IN b) & (~(3 IN b)) & (31 IN b) THEN
    Out.String("incl_excl=ok")
  ELSE
    Out.String("incl_excl=bad")
  END ;
  Out.Ln;

  (* Dynamic range set constructor *)
  i := 5; cnt := 9;
  a := {i..cnt};
  Out.String("dyn="); Out.Int(CountBits(a), 0); Out.Ln
END Test04.
