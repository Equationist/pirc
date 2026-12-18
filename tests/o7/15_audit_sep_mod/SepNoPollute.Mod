MODULE SepNoPollute;
  (* Imports SepB which transitively references SepA; SepA must NOT pollute topScope. *)
  IMPORT SepB;

  VAR
    SepA: INTEGER;
    u: SepB.U;

  PROCEDURE Run*(): INTEGER;
  BEGIN
    SepA := 70;
    SepB.MakeU(7, u);
    RETURN SepA + u.t.x
  END Run;
END SepNoPollute.
