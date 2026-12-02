-- Neg 62: Overlapping components in record representation clause (RM 13.5.1(13))
procedure Neg_62_Rep_Overlap_Comp is
   type Rec is record
      A : Integer;
      B : Integer;
   end record;
   for Rec use record
      A at 0 range 0 .. 31;
      B at 0 range 16 .. 47;
   end record;
begin
   null;
end Neg_62_Rep_Overlap_Comp;
