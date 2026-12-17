MODULE Test13;
(* Runtime trap test: negative runtime divisor must trap (trap 8) *)
  VAR d, q: INTEGER;
BEGIN
  d := -3;
  q := (-7) DIV d
END Test13.
