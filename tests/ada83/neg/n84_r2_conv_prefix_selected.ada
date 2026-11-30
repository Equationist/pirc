-- [M16] Type conversion cannot be the prefix of a selected component in Ada 83 (LRM 4.1.3).
procedure N84_R2_Conv_Prefix_Selected is
   type R1 is record
      A : Integer;
   end record;
   type R2 is new R1;
   X : R2 := (A => 5);
   Y : Integer;
begin
   Y := R1 (X).A;
end N84_R2_Conv_Prefix_Selected;
