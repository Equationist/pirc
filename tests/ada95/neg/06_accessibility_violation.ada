-- Neg 06: 'Access accessibility level violation (RM 3.10.2(28))
procedure Neg_06_Accessibility_Violation is
   type Global_Ptr is access all Integer;
   G : Global_Ptr;
   procedure Inner is
      Local : aliased Integer := 10;
   begin
      G := Local'Access;
   end Inner;
begin
   Inner;
end Neg_06_Accessibility_Violation;
