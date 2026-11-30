-- Adversarial regression: 08_1_4_visibility_use / vis-04
procedure T03c_Ambig_Enclosing is
   procedure P (A : Integer) is
      Only_In_Outer : Integer := A;
      procedure P (B : Boolean) is
         Y : Integer := P.Only_In_Outer;
      begin
         null;
      end P;
   begin
      P (True);
   end P;
begin
   P (1);
end T03c_Ambig_Enclosing;
