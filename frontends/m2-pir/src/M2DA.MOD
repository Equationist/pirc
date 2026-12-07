IMPLEMENTATION MODULE M2DA;  (* NW 20.5.84; WH 19.8.86; HS 21.3.91 *)
                             (* PIR v1.0.0 refactoring, 2026       *)

  FROM SYSTEM   IMPORT ADDRESS, VAL;
  FROM System   IMPORT Allocate;
  FROM Terminal IMPORT WriteErrString, WriteErrLn;

  CONST HeapSize = 4194304D; (* 4 MB compiler arena *)

  VAR base, current, last: ADDRESS;

  PROCEDURE ALLOCATE(VAR a: ADDRESS; n: INTEGER);
    VAR sz: LONGINT;
  BEGIN
    (* Align every compiler allocation to 8 bytes for 64-bit targets *)
    sz := LONG(n);
    IF sz < 0D THEN sz := 0D END;
    sz := ((sz + 7D) DIV 8D) * 8D;
    a := current;
    current := current + VAL(ADDRESS, sz);
    IF current >= last THEN
      WriteErrString("m2-pir: compiler heap exhausted");
      WriteErrLn;
      HALT
    END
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
        RETURN 1
    | Int, Word, Set:
        RETURN 2
    | Double, LWord, Real:
        RETURN 4
    | LongReal:
        RETURN 8
    | Pointer, Addr, ProcTyp, Opaque:
        RETURN PtrSize
    | Range:
        RETURN TypeAlign(t^.RBaseTyp)
    | Array:
        IF t^.dyn THEN RETURN PtrSize
        ELSE RETURN TypeAlign(t^.ElemTyp)
        END
    | Record:
        maxA := 1;
        fld := t^.firstFld;
        WHILE fld # NIL DO
          a := TypeAlign(fld^.typ);
          IF a > maxA THEN maxA := a END;
          fld := fld^.next;
        END;
        RETURN maxA
    END;
  END TypeAlign;

BEGIN
  PtrSize := 8;
  rngchk := TRUE;
  ovflchk := FALSE;
  Allocate(base, HeapSize);
  IF base = NIL THEN
    WriteErrString("m2-pir: cannot allocate compiler heap");
    WriteErrLn;
    HALT
  END;
  current := base;
  last := base + VAL(ADDRESS, HeapSize);
END M2DA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
