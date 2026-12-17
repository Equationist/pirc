MODULE Test14;
(* Runtime trap test: fixed := open of empty record when LEN(open) > LEN(fixed) *)
  TYPE
    Empty = RECORD END ;

  VAR
    src: ARRAY 5 OF Empty;

  PROCEDURE CopyToFixed(a: ARRAY OF Empty);
    VAR dst: ARRAY 2 OF Empty;
  BEGIN
    dst := a
  END CopyToFixed;

BEGIN
  CopyToFixed(src)
END Test14.
