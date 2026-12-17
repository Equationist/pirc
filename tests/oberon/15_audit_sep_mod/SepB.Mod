MODULE SepB;
  IMPORT SepA;

  TYPE
    T2* = SepA.T1;
    U* = RECORD
      t*: SepA.T1
    END ;
    Box2* = SepA.Box;

  PROCEDURE MakeU*(v: INTEGER; VAR u: U);
  BEGIN u.t.x := v
  END MakeU;

  PROCEDURE CheckBox*(VAR b: Box2): BOOLEAN;
  BEGIN RETURN (b.h^ IS SepA.Base) & (b.oh^ IS SepA.Base)
  END CheckBox;
END SepB.
