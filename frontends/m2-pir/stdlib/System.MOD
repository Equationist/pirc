IMPLEMENTATION MODULE System;

  FROM SYSTEM IMPORT ADDRESS;
  FROM M2RT IMPORT Alloc, Free, Halt;

  PROCEDURE Allocate(VAR a: ADDRESS; size: LONGINT);
  BEGIN
    a := Alloc(size);
  END Allocate;

  PROCEDURE Deallocate(VAR a: ADDRESS);
  BEGIN
    Free(a);
    a := NIL;
  END Deallocate;

  PROCEDURE HALTX(code: INTEGER);
  BEGIN
    Halt(code);
  END HALTX;

END System.
