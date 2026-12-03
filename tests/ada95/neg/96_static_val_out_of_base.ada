-- RM 4.9(35): Static expression outside base range of its type is illegal
procedure Neg_96_Static_Val_Out_Of_Base is
   type Color is (Red, Green, Blue);
   Bad : constant Color := Color'Val (99); -- ERROR: RM 4.9(35)
begin
   if Bad = Red then
      null;
   end if;
end Neg_96_Static_Val_Out_Of_Base;
