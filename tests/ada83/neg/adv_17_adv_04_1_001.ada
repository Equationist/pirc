-- Adversarial regression: 04_1_names_slices / ADV-04_1-001
with Text_IO; use Text_IO;
procedure Bug1_Conv_Prefix is
   type A1 is array (1 .. 3) of Integer;
   type A2 is array (1 .. 3) of Integer;
   type R1 is record F : Integer; end record;
   type R2 is new R1;
   type P1 is access A1;
   type P2 is new P1;
   X : A1 := (10, 20, 30);
   Y : R1 := (F => 42);
   P : P1 := new A1'(1, 2, 3);
   V : Integer;
begin
   V := A2 (X) (2) + A2 (X) (2 .. 3)'Length + R2 (Y).F + A2 (X)'First;
   P2 (P) (2) := 99;
   Put_Line ("V=" & Integer'Image (V) & " P2=" & Integer'Image (P (2)));
end Bug1_Conv_Prefix;
