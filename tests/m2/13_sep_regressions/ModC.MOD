IMPLEMENTATION MODULE ModC;
  (* Importing Color must NOT leak ModA.Default (CONST Default = Red) *)
  FROM ModA IMPORT Color;
  (* 2nd import of same module Helper with opaque Handle *)
  FROM Helper IMPORT Handle, Init;
  FROM Helper IMPORT Get, Done;

  VAR Default: INTEGER;

  PROCEDURE Check(): INTEGER;
    VAR c: Color;
        h1, h2: Handle;
        res: INTEGER;
  BEGIN
    Default := 10;
    c := Green;
    h1 := Init(30);
    h2 := h1;
    res := 0;
    IF (h1 # NIL) & (h1 = h2) THEN
      res := Default + ORD(c) + Get(h1);
    END;
    Done(h1);
    IF h1 # NIL THEN res := -1 END;
    RETURN res
  END Check;

END ModC.
