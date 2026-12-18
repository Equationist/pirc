-- Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
-- Cross-platform portability probe for Ada 83 (ada-pir).
-- Returns 42 on full pass, or 1..8 identifying the failing sub-check.

function Port_Test return Integer is
   type Rec is record
      Tag  : Character;
      Val  : Integer;
      Flag : Boolean;
      Tail : Integer;
   end record;

   type Item is record
      K : Integer;
      C : Character;
   end record;

   type Item_Arr is array (0 .. 3) of Item;

   type Pair is record
      A   : Integer;
      B   : Integer;
      Tag : Character;
   end record;

   type Tab_Arr is array (0 .. 3) of Integer;
   G_Tab : Tab_Arr := (11, -22, 33, -44);
   G_Acc : Integer := 100;

   R     : Rec;
   Items : Item_Arr;
   P, Q  : Pair;
   Sw    : Integer := 0;

   procedure Mutate_Rec (P : in out Rec) is
   begin
      if Character'Pos (P.Tag) /= 65 or else P.Val /= 1193046
         or else (not P.Flag) or else P.Tail /= -77777
      then
         P.Val := -1;
         return;
      end if;
      P.Tag  := Character'Val (88);
      P.Val  := P.Val + 1000;
      P.Flag := False;
      P.Tail := P.Tail - 223;
   end Mutate_Rec;

   function Sum_Items (Arr : Item_Arr) return Integer is
      Total : Integer := 0;
   begin
      for I in 0 .. 3 loop
         Total := Total + Arr (I).K + Character'Pos (Arr (I).C);
      end loop;
      return Total;
   end Sum_Items;

   function Sum10 (A0, A1, A2, A3, A4, A5, A6, A7, A8, A9 : Integer) return Integer is
   begin
      return A0 * 1 + A1 * 2 + A2 * 3 + A3 * 4 + A4 * 5 +
             A5 * 6 + A6 * 7 + A7 * 8 + A8 * 9 + A9 * 10;
   end Sum10;

   function Transform_Pair (P : Pair) return Pair is
      Out_P : Pair;
   begin
      Out_P.A   := P.A + 10;
      Out_P.B   := P.B - 5;
      Out_P.Tag := Character'Val (Character'Pos (P.Tag) + 1);
      return Out_P;
   end Transform_Pair;

   function Rec_Mix (N, X : Integer) return Integer is
      A, B, C, Sub : Integer;
   begin
      if N <= 0 then
         return X;
      end if;
      A   := X + N * 3;
      B   := X - N * 2;
      C   := Sum10 (1, -2, 3, -4, 5, -6, 7, -8, 9, -10);
      Sub := Rec_Mix (N - 1, X + 1);
      return Sub + A * 2 - B + (C + 55);
   end Rec_Mix;

   procedure Bump_Global (Idx, Delta_V : Integer) is
   begin
      G_Acc := G_Acc + G_Tab (Idx) + Delta_V;
      G_Tab (Idx) := G_Tab (Idx) + 1;
   end Bump_Global;

   function Dispatch (K : Integer) return Integer is
   begin
      case K is
         when 0  => return 3;
         when 1  => return 7;
         when 2  => return -5;
         when 5  => return 19;
         when 10 => return 31;
         when others => return K * 2;
      end case;
   end Dispatch;

   function Check_Arith (Nv, Dv : Integer) return Integer is
      Q, R : Integer;
   begin
      Q := Nv / Dv;
      R := Nv rem Dv;
      if Q /= -3 or else R /= -2 then
         return 0;
      end if;
      if (Nv mod Dv) /= 3 then
         return 0;
      end if;
      return 1;
   end Check_Arith;

begin
   -- 1. Mixed-width record layout, padding & in-out mutation
   R := (Tag => Character'Val (65), Val => 1193046, Flag => True, Tail => -77777);
   Mutate_Rec (R);
   if Character'Pos (R.Tag) /= 88 or else R.Val /= 1194046
      or else R.Flag or else R.Tail /= -78000
   then
      return 1;
   end if;

   -- 2. Array of records (tail padding & stride)
   for I in 0 .. 3 loop
      Items (I).K := (I + 1) * 1000;
      Items (I).C := Character'Val ((I + 1) * 10);
   end loop;
   if Sum_Items (Items) /= 10100 then
      return 2;
   end if;

   -- 3. 10-argument calling convention
   if Sum10 (1, -2, 3, -4, 5, -6, 7, -8, 9, -10) /= -55 then
      return 3;
   end if;

   -- 4. Record by-value passing & return
   P := (A => 100, B => -30, Tag => Character'Val (5));
   Q := Transform_Pair (P);
   if Q.A /= 110 or else Q.B /= -35 or else Character'Pos (Q.Tag) /= 6
      or else P.A /= 100 or else P.B /= -30 or else Character'Pos (P.Tag) /= 5
   then
      return 4;
   end if;

   -- 5. Recursion & callee-saved register preservation
   if Rec_Mix (5, 10) /= 195 then
      return 5;
   end if;

   -- 6. Signed div / rem / mod semantics
   if Check_Arith (-17, 5) = 0 then
      return 6;
   end if;

   -- 7. Static/outer-frame array initialization & mutation via static link
   Bump_Global (0, 5);
   Bump_Global (1, 10);
   Bump_Global (3, 44);
   if G_Acc /= 104 or else G_Tab (0) + G_Tab (1) + G_Tab (2) + G_Tab (3) /= -19 then
      return 7;
   end if;

   -- 8. Case statement dispatch
   for K in 0 .. 10 loop
      Sw := Sw + Dispatch (K);
   end loop;
   if Sw /= 129 then
      return 8;
   end if;

   return 42;
end Port_Test;
