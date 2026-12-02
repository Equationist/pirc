-- RM 3.10.2(27): 'Access requires static subtype match for scalar designated subtype
procedure Neg_72_Access_Static_Subtype_Mismatch is
   subtype S1 is Integer range 1 .. 10;
   subtype S2 is Integer range 1 .. 20;
   type Acc_S1 is access all S1;
   X : aliased S2 := 5;
   P : Acc_S1 := X'Access;
begin
   null;
end Neg_72_Access_Static_Subtype_Mismatch;
