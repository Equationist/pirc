-- Neg 05: 'Access on non-aliased object (RM 3.10.2(26))
procedure Neg_05_Non_Aliased_Access is
   type P is access all Integer;
   X : Integer := 1;
   Ptr : P := X'Access;
begin
   null;
end Neg_05_Non_Aliased_Access;
