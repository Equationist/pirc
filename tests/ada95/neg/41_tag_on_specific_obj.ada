-- Neg 41: 'Tag attribute not allowed on specific tagged object in Ada 95 (RM 3.9(16))
with Ada.Tags;
procedure Neg_41_Tag_On_Specific_Obj is
   type Base is tagged record
      X : Integer := 0;
   end record;
   B : Base;
   T : Ada.Tags.Tag := B'Tag;
begin
   null;
end Neg_41_Tag_On_Specific_Obj;
