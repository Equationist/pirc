-- Neg 40: Access type conversion to shallower accessibility level (RM 4.6(17))
procedure Neg_40_Access_Conv_Accessibility is
   type Global_Ptr is access all Integer;
   G : Global_Ptr;
   procedure Inner is
      type Local_Ptr is access all Integer;
      X : aliased Integer := 1;
      L : Local_Ptr := X'Access;
   begin
      G := Global_Ptr (L);
   end Inner;
begin
   Inner;
end Neg_40_Access_Conv_Accessibility;
