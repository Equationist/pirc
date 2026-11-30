-- Adversarial regression: 06_4_6_params_returns / ADV-06-001
with Text_IO; use Text_IO;
procedure Repro_Bug1 is
   X : Integer := 1;
   Y : Integer := 1;
   function My_Eq (A, B : Integer) return Boolean;
   function "=" (A, B : Integer) return Boolean renames My_Eq;
   function My_Eq (A, B : Integer) return Boolean is
   begin
      return False;
   end My_Eq;
begin
   Put_Line ("X=Y:" & Boolean'Image (X = Y) & " X/=Y:" & Boolean'Image (X /= Y));
end Repro_Bug1;
