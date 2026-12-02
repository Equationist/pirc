-- Neg 23: Discriminant part not allowed on scalar type (RM 3.7(2), b33101a)
procedure Neg_23_Discrim_On_Scalar is
   type Bad (D : Integer) is range 1 .. 10;
begin
   null;
end Neg_23_Discrim_On_Scalar;
