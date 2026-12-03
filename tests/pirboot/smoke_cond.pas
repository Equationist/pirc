PROGRAM SmokeCond;
{ Outer { nested } comment }
FUNCTION Fact(N: Integer): Integer;
BEGIN
  IF n <= 1 THEN
    Result := 1
  ELSE
    Result := n * Fact(n - 1);
END;

BEGIN
  {$IFDEF USE_FACT}
    Result := Fact(5) - 78;
  {$ELSE}
    Result := 10;
  {$ENDIF}
  (* Expect 42 when USE_FACT is defined *)
END.
