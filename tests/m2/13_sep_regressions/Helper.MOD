IMPLEMENTATION MODULE Helper;
  FROM Storage IMPORT ALLOCATE, DEALLOCATE;
  FROM SYSTEM IMPORT TSIZE;

  TYPE
    Rec = RECORD val: INTEGER END;
    Handle = POINTER TO Rec;

  PROCEDURE Init(v: INTEGER): Handle;
    VAR h: Handle;
  BEGIN
    ALLOCATE(h, TSIZE(Rec));
    h^.val := v;
    RETURN h
  END Init;

  PROCEDURE Get(h: Handle): INTEGER;
  BEGIN
    RETURN h^.val
  END Get;

  PROCEDURE Done(VAR h: Handle);
  BEGIN
    IF h # NIL THEN
      DEALLOCATE(h, TSIZE(Rec));
      h := NIL;
    END;
  END Done;

END Helper.
