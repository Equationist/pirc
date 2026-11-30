-- Adversarial regression: 07_4_private_limited / BUG-074-04
procedure S06_Missing_Full_Defc is
   package P is
      type T is private;
      C : constant T;
   private
      type T is new Integer;
   end P;
begin
   null;
end S06_Missing_Full_Defc;
