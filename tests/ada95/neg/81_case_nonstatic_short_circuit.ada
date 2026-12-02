-- RM 5.4(5), 4.9(12): Non-static short-circuit expression in case choice
procedure Neg_81_Case_Nonstatic_Short_Circuit is
   function Dyn return Boolean is
   begin
      return True;
   end Dyn;
   B : Boolean := True;
begin
   case B is
      when False and then Dyn => null;
      when others             => null;
   end case;
end Neg_81_Case_Nonstatic_Short_Circuit;
