-- Neg 24: Access discriminant only allowed on limited types (RM 3.7(9))
procedure Neg_24_Access_Discrim_Nonlimited is
   type R (P : access Integer) is record
      V : Integer;
   end record;
begin
   null;
end Neg_24_Access_Discrim_Nonlimited;
