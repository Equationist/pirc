-- Neg 15: Access to constant assigned to access-to-variable (RM 3.10.2)
procedure Neg_15_Const_To_Var_Access is
   type Var_Ptr is access all Integer;
   C : aliased constant Integer := 42;
   P : Var_Ptr := C'Access;
begin
   null;
end Neg_15_Const_To_Var_Access;
