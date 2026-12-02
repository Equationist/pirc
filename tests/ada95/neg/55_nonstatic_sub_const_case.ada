-- Neg 55: Constant of non-static subtype used as case choice (RM 4.9(5))
procedure Neg_55_Nonstatic_Sub_Const_Case is
   N : Integer := 10;
   subtype Dyn is Integer range 1 .. N;
   C : constant Dyn := 1;
   X : Integer := 1;
begin
   case X is
      when C      => null;
      when others => null;
   end case;
end Neg_55_Nonstatic_Sub_Const_Case;
