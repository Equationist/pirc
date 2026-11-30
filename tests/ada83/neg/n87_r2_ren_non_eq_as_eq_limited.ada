-- [M21a] Renaming a non-equality function as "=" for a non-limited type is illegal (LRM 6.7(4)/8.5(7)).
procedure N87_R2_Ren_Non_Eq_As_Eq is
   type Rec is record
      X : Integer;
   end record;
   function My_Eq (A, B : Rec) return Boolean is
   begin
      return A.X = B.X;
   end My_Eq;
   function "=" (A, B : Rec) return Boolean renames My_Eq;
begin
   null;
end N87_R2_Ren_Non_Eq_As_Eq;
