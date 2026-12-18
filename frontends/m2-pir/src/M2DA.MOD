IMPLEMENTATION MODULE M2DA;  (* NW 20.5.84; WH 19.8.86; HS 21.3.91 *)
                             (* PIR v1.0.0 refactoring, 2026       *)

  FROM SYSTEM   IMPORT ADDRESS, VAL;
  FROM System   IMPORT Allocate;
  FROM Terminal IMPORT WriteErrString, WriteErrLn;
  IMPORT M2RT;

  CONST HeapSize = 4194304D; (* 4 MB compiler arena *)

  VAR base, current, last: ADDRESS;

  PROCEDURE ALLOCATE(VAR a: ADDRESS; n: INTEGER);
    VAR sz: LONGINT;
  BEGIN
    IF n < 0 THEN
      WriteErrString("m2-pir: negative compiler heap allocation");
      WriteErrLn;
      M2RT.Halt(1)
    END;
    (* Align every compiler allocation to 8 bytes for 64-bit targets *)
    sz := ((LONG(n) + 7D) DIV 8D) * 8D;
    IF VAL(ADDRESS, sz) > last - current THEN
      WriteErrString("m2-pir: compiler heap exhausted");
      WriteErrLn;
      M2RT.Halt(1)
    END;
    a := current;
    current := current + VAL(ADDRESS, sz)
  END ALLOCATE;

  PROCEDURE ResetHeap(a: ADDRESS);
  BEGIN
    current := a
  END ResetHeap;

  PROCEDURE TypeAlign(t: StrPtr): INTEGER;
    VAR a, maxA: INTEGER;
        fld: ObjPtr;
  BEGIN
    IF t = NIL THEN RETURN 1 END;
    CASE t^.form OF
      Undef, Byte, Bool, Char, Enum, String:
        a := 1
    | Int, Word, Set:
        a := 2
    | Double, LWord, Real:
        a := 4
    | LongReal:
        a := 8
    | Pointer, Addr, ProcTyp, Opaque:
        a := PtrSize
    | Range:
        a := TypeAlign(t^.RBaseTyp)
    | Array:
        IF t^.dyn THEN a := PtrSize
        ELSE a := TypeAlign(t^.ElemTyp)
        END
    | Record:
        maxA := 1;
        fld := t^.firstFld;
        WHILE fld # NIL DO
          a := TypeAlign(fld^.typ);
          IF a > maxA THEN maxA := a END;
          fld := fld^.next;
        END;
        a := maxA
    END;
    IF (TargetAlign > 0) & (a > TargetAlign) THEN a := TargetAlign END;
    IF a < 1 THEN a := 1 END;
    RETURN a
  END TypeAlign;

BEGIN
  PtrSize := 8;
  TargetAlign := 8;
  rngchk := TRUE;
  ovflchk := FALSE;
  Allocate(base, HeapSize);
  IF base = NIL THEN
    WriteErrString("m2-pir: cannot allocate compiler heap");
    WriteErrLn;
    M2RT.Halt(1)
  END;
  current := base;
  last := base + VAL(ADDRESS, HeapSize);
END M2DA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
