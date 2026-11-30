-- Adversarial regression: 13_1_5_rep_clauses / 13_1_5-11
with Text_IO; use Text_IO;
procedure B11_Priv_Before_Full is
   package P is
      type T is private;
      for T'Size use 32;
   private
      type T is record A, B, C : Integer; end record;
   end P;
begin
   Put_Line ("P.T'Size=" & Integer'Image (P.T'Size));
end B11_Priv_Before_Full;
