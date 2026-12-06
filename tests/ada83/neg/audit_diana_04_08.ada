-- A83-04-08: premature use of uncompleted private type in T'Constrained and T'Base'Size (RM83 7.4.1(4))
procedure Audit_Diana_04_08 is
   package Q is
      type T is private;
      B : constant Boolean := T'Constrained;
      N : constant Integer := T'Base'Size;
   private
      type T is new Integer;
   end Q;
begin
   null;
end Audit_Diana_04_08;
