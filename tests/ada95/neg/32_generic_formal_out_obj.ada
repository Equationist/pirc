-- Neg 32: Generic formal object cannot have mode out (RM 12.4(2), bc1101a)
procedure Neg_32_Generic_Formal_Out_Obj is
   generic
      X : out Integer;
   package G is
      Y : Integer := 0;
   end G;
begin
   null;
end Neg_32_Generic_Formal_Out_Obj;
