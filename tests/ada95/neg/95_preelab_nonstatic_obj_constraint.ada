-- RM 10.2.1(5): Preelaborate package cannot have non-static object constraint
package Neg_95_Preelab_Nonstatic_Obj_Constraint is
   pragma Preelaborate;
   function Get_Len return Positive;
   type Arr is array (Positive range <>) of Integer;
   Bad_Obj : Arr (1 .. Get_Len); -- ERROR: RM 10.2.1(5)
end Neg_95_Preelab_Nonstatic_Obj_Constraint;
