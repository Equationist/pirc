-- Adversarial regression: 07_4_private_limited / BUG-074-01
with Text_IO; use Text_IO;
procedure S03_Use_Disc is
   package P is
      type T (D : Integer) is private;
   private
      type T is new Integer;
   end P;
   X : P.T (42);
begin
   Put_Line ("X.D =" & Integer'Image (X.D));
end S03_Use_Disc;
