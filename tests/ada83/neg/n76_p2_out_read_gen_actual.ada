-- Negative test (LRM 6.2(5)): reading OUT parameter in generic instantiation actual
procedure N76_P2_Out_Read_Gen_Actual is
   generic
      Val : in Integer;
   package Gen is
      X : Integer := Val;
   end Gen;

   procedure Bad (P : out Integer) is
      package Inst is new Gen (Val => P);
   begin
      P := Inst.X;
   end Bad;
begin
   null;
end N76_P2_Out_Read_Gen_Actual;
