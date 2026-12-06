-- A83-13-08: 'Constrained illegally applied to task type and array-of-private type (RM83 3.7.4(2)-(3))
procedure Audit_Diana_13_08 is
   package P is
      type Priv is private;
   private
      type Priv is new Integer;
   end P;
   type Arr is array (1 .. 5) of P.Priv;
   task type Tk;
   B1 : Boolean := Tk'Constrained;
   B2 : Boolean := Arr'Constrained;
   task body Tk is begin null; end Tk;
begin
   null;
end Audit_Diana_13_08;
