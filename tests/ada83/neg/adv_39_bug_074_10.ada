-- Adversarial regression: 07_4_private_limited / BUG-074-10
with Text_IO; use Text_IO;
procedure S28b_Size_Before_Full_Val is
   package P is
      type T is private;
      S : constant Integer := T'Size;
   private
      type T is array (1 .. 10) of Integer;
   end P;
begin
   Put_Line (Integer'Image (P.S));
end S28b_Size_Before_Full_Val;
