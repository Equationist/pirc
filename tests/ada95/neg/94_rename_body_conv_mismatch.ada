-- RM 8.5.4(5), 6.3.1: Renaming-as-body must have matching calling convention
procedure Neg_94_Rename_Body_Conv_Mismatch is
   procedure C_Target (X : Integer);
   pragma Convention (C, C_Target);
   procedure C_Target (X : Integer) is
   begin
      if X = 0 then null; end if;
   end C_Target;

   procedure Ada_Spec (X : Integer);
   type Acc_P is access procedure (X : Integer);
   P : constant Acc_P := Ada_Spec'Access; -- Freezes Ada_Spec with Ada convention
   procedure Ada_Spec (X : Integer) renames C_Target; -- ERROR: RM 8.5.4(5), 6.3.1(16)
begin
   P (1);
end Neg_94_Rename_Body_Conv_Mismatch;
