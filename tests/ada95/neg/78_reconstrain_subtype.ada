-- RM 3.6.1(5): Cannot apply index constraint to already-constrained array subtype
procedure Neg_78_Reconstrain_Subtype is
   type Arr is array (1 .. 10) of Integer;
   subtype Bad is Arr (1 .. 5);
begin
   null;
end Neg_78_Reconstrain_Subtype;
