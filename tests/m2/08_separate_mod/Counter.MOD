IMPLEMENTATION MODULE Counter;

  FROM Storage IMPORT ALLOCATE, DEALLOCATE;
  FROM SYSTEM IMPORT TSIZE;

  TYPE
    CounterRec = RECORD
                   val: INTEGER;
                 END;
    Handle = POINTER TO CounterRec;

  PROCEDURE New(init: INTEGER): Handle;
    VAR h: Handle;
  BEGIN
    ALLOCATE(h, TSIZE(CounterRec));
    h^.val := init;
    INC(GlobalCount);
    RETURN h;
  END New;

  PROCEDURE Bump(h: Handle; delta: INTEGER);
  BEGIN
    h^.val := h^.val + delta;
  END Bump;

  PROCEDURE Get(h: Handle): INTEGER;
  BEGIN
    RETURN h^.val;
  END Get;

  PROCEDURE Free(VAR h: Handle);
  BEGIN
    DEALLOCATE(h, TSIZE(CounterRec));
  END Free;

BEGIN
  GlobalCount := 100;
END Counter.
