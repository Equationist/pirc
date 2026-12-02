-- RM 3.10.1(8): Incomplete type cannot be used as subtype of object before completion
procedure Neg_90_Incomplete_Type_Obj is
   type Node;
   X : Node;
   type Node is record
      V : Integer := 0;
   end record;
begin
   null;
end Neg_90_Incomplete_Type_Obj;
