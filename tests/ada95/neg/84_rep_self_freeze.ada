-- RM 13.14(4), 13.1(9): Attribute in representation clause freezes the type itself
procedure Neg_84_Rep_Self_Freeze is
   type T is range 1 .. 10;
   for T'Size use T'Size;
begin
   null;
end Neg_84_Rep_Self_Freeze;
