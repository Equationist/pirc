with Ada.Text_IO; use Ada.Text_IO;

procedure Test_02_Arrays_Slices_Strings is
   type Int_Arr is array (Positive range <>) of Integer;
   subtype Arr5 is Int_Arr (1 .. 5);
   type Mat2x3 is array (1 .. 2, 1 .. 3) of Integer;
   type Bool_Arr is array (1 .. 4) of Boolean;

   function Sum (A : Int_Arr) return Integer is
      Tot : Integer := 0;
   begin
      for I in A'Range loop
         Tot := Tot + A (I);
      end loop;
      return Tot;
   end Sum;

   A : Arr5 := (10, 20, 30, 40, 50);
   B : Int_Arr (10 .. 14) := (others => 1);
   M : Mat2x3 := ((1, 2, 3), (4, 5, 6));
   S1 : String := "Hello";
   S2 : String := ", Ada 95!";
   S3 : String := S1 & S2;
   BA1 : Bool_Arr := (True, False, True, False);
   BA2 : Bool_Arr := (True, True, False, False);
   BA3 : Bool_Arr;
begin
   Put_Line ("SUM_A=" & Integer'Image (Sum (A)));
   Put_Line ("SLICE=" & Integer'Image (Sum (A (2 .. 4))));
   B := A; -- array sliding!
   Put_Line ("SLIDE=" & Integer'Image (B (10) + B (14)));
   Put_Line ("MAT=" & Integer'Image (M (1, 2) + M (2, 3)));
   Put_Line ("STR=" & S3);
   Put_Line ("STR_LEN=" & Integer'Image (S3'Length));
   Put_Line ("STR_SLICE=" & S3 (8 .. 13));
   BA3 := BA1 and BA2;
   if BA3 (1) and then not BA3 (2) and then not BA3 (3) then
      Put_Line ("BOOL_ARR=OK");
   end if;
end Test_02_Arrays_Slices_Strings;
