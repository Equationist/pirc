-- Adversarial regression: 07_4_private_limited / BUG-074-07
with Text_IO; use Text_IO;
procedure S14b_Runtime is
   package P is
      type T (D : Integer := 1) is private;
      subtype S1 is T (1);
      subtype S2 is T (2);
      C : constant S1;
   private
      type T (D : Integer := 1) is record
         V : Integer := 0;
      end record;
      C : constant S2 := (D => 2, V => 99);
   end P;
begin
   Put_Line ("P.C.D =" & Integer'Image (P.C.D));
end S14b_Runtime;
