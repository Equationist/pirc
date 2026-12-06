-- Smoke test for Ada bootstrap subset and Stage-0 Ada compiler (ada_s0).
with Ada.Text_IO;
use Ada.Text_IO;

procedure Ada_S0_Smoke is
   type Color is (Red, Green, Blue);

   type Point is record
      X : Integer;
      Y : Integer;
   end record;

   type Int_Arr is array (1 .. 5) of Integer;

   G_Counter : Integer := 0;

   function Fact (N : Integer) return Integer is
   begin
      if N <= 1 then
         return 1;
      else
         return N * Fact (N - 1);
      end if;
   end Fact;

   function Fib (N : Integer) return Integer is
   begin
      if N <= 0 then
         return 0;
      elsif N = 1 then
         return 1;
      else
         return Fib (N - 1) + Fib (N - 2);
      end if;
   end Fib;

   procedure Bump (Val : in out Integer; Step : Integer) is
   begin
      Val := Val + Step;
      G_Counter := G_Counter + 1;
   end Bump;

   function Classify (X : Integer) return Integer is
   begin
      case X is
         when 0 =>
            return 100;
         when 1 | 2 =>
            return 200;
         when 3 .. 5 =>
            return 300;
         when others =>
            return 999;
      end case;
   end Classify;

   function Color_Score (C : Color) return Integer is
   begin
      case C is
         when Red =>
            return 10;
         when Green =>
            return 20;
         when Blue =>
            return 30;
         when others =>
            return 0;
      end case;
   end Color_Score;

   P : Point;
   Arr : Int_Arr;
   Sum : Integer := 0;
   Rev_Sum : Integer := 0;
   W : Integer := 1;
   Acc : Integer := 0;
   V : Integer := 10;
begin
   -- Recursion
   WriteLn ("fact6=", Fact (6));
   WriteLn ("fib10=", Fib (10));

   -- Procedures + in out parameter + global state
   Bump (V, 5);
   Bump (V, 7);
   WriteLn ("bump=", V, " cnt=", G_Counter);

   -- Records
   P.X := 3;
   P.Y := 4;
   WriteLn ("pt=", P.X * P.X + P.Y * P.Y);

   -- Arrays + for loop + reverse for loop
   for I in 1 .. 5 loop
      Arr (I) := I * 10;
   end loop;

   for I in 1 .. 5 loop
      Sum := Sum + Arr (I);
   end loop;

   for I in reverse 1 .. 5 loop
      Rev_Sum := Rev_Sum * 10 + (Arr (I) / 10);
   end loop;
   WriteLn ("arr_sum=", Sum, " rev=", Rev_Sum);

   -- While loop + exit when
   while W <= 20 loop
      Acc := Acc + W;
      exit when W = 5;
      W := W + 1;
   end loop;
   WriteLn ("while_exit=", Acc);

   -- Case/when (value, multi-choice, range, others, enum)
   WriteLn ("case=", Classify (0), ",", Classify (2), ",", Classify (4), ",", Classify (9));
   WriteLn ("color=", Color_Score (Red) + Color_Score (Green) + Color_Score (Blue));

   -- Boolean logic and mod/rem
   if (17 mod 5 = 2) and (10 /= 20) and not (5 > 10) then
      WriteLn ("logic=ok");
   else
      WriteLn ("logic=fail");
   end if;
end Ada_S0_Smoke;
