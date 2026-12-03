-- RM 4.5.2(2): Specific tagged operand cannot be tested against a descendant specific type
procedure Neg_91_Tagged_Membership_Specific is
   package P is
      type Root is tagged record
         A : Integer := 0;
      end record;
      type Child is new Root with record
         B : Integer := 0;
      end record;
   end P;
   R : P.Root;
   B : Boolean;
begin
   B := R in P.Child; -- ERROR: RM 4.5.2(2)
   if B then
      null;
   end if;
end Neg_91_Tagged_Membership_Specific;
