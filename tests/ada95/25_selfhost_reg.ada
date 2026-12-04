-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Self-hosting & compiler conformance regression tests:
--   1. Abstract "=" on private and limited private untagged types (RM 3.9.3(3))
--   2. Generic formal subprogram "=" default with use-visible package (RM 12.3(18))
--   3. Aggregate (1 => ASCII.LF) passed to overloaded Ada.Strings.Fixed.Index (RM 4.3(3))
--   4. Unconstrained String & class-wide Root'Class returned from declare block
--      with secondary-stack use, called twice in concatenation (Skip_SS regression)
--   5. Deep chained string concatenation (30 terms)
--   6. Concurrent activations of two tasks allocating local access-to-task subtasks

with Ada.Strings.Fixed;
with Ada.Strings.Maps;
with Ada.Strings.Unbounded;
with Ada.Text_IO;

procedure Test_25_Selfhost_Reg is
   use Ada.Text_IO;

   -- -------------------------------------------------------------------------
   -- 1. Abstract "=" on private & limited private untagged types (RM 3.9.3(3))
   -- -------------------------------------------------------------------------
   package Abs_Eq_Pkg is
      type Priv_Handle is private;
      function "=" (Left, Right : Priv_Handle) return Boolean is abstract;
      function Make_Priv (V : Integer) return Priv_Handle;
      function Same_Priv (A, B : Priv_Handle) return Boolean;

      type Lim_Handle is limited private;
      function "=" (Left, Right : Lim_Handle) return Boolean is abstract;
      procedure Init_Lim (H : out Lim_Handle; V : Integer);
      function Same_Lim (A, B : Lim_Handle) return Boolean;
   private
      type Priv_Handle is record
         Id : Integer := 0;
      end record;

      type Lim_Handle is limited record
         Id : Integer := 0;
      end record;
   end Abs_Eq_Pkg;

   package body Abs_Eq_Pkg is
      function Make_Priv (V : Integer) return Priv_Handle is
      begin
         return (Id => V);
      end Make_Priv;

      function Same_Priv (A, B : Priv_Handle) return Boolean is
      begin
         return A.Id = B.Id;
      end Same_Priv;

      procedure Init_Lim (H : out Lim_Handle; V : Integer) is
      begin
         H.Id := V;
      end Init_Lim;

      function Same_Lim (A, B : Lim_Handle) return Boolean is
      begin
         return A.Id = B.Id;
      end Same_Lim;
   end Abs_Eq_Pkg;

   -- -------------------------------------------------------------------------
   -- 2. Generic formal "=" with use-visible package (RM 12.3(18))
   -- -------------------------------------------------------------------------
   generic
      type Elem is private;
      with function "=" (Left, Right : Elem) return Boolean is <>;
   package Gen_Box is
      type Box is record
         Val : Elem;
      end record;
      function Matches (B : Box; Target : Elem) return Boolean;
   end Gen_Box;

   package body Gen_Box is
      function Matches (B : Box; Target : Elem) return Boolean is
      begin
         return B.Val = Target;
      end Matches;
   end Gen_Box;

   -- -------------------------------------------------------------------------
   -- 4. Unconstrained String & Root'Class returned from declare block (Skip_SS)
   -- -------------------------------------------------------------------------
   function Format_Pair (Tag : String; N : Integer) return String is
   begin
      declare
         Tmp : constant String := "[" & Tag & ":" & Integer'Image (N) & "]";
      begin
         return Tmp & "!";
      end;
   end Format_Pair;

   package CW_Pkg is
      type Root is tagged record
         Tag_Val : Integer := 0;
      end record;
      function Describe (X : Root) return String;

      type Child is new Root with record
         Extra : Integer := 0;
      end record;
      function Describe (X : Child) return String;

      function Make_CW (Flag : Boolean; V : Integer) return Root'Class;
   end CW_Pkg;

   package body CW_Pkg is
      function Describe (X : Root) return String is
      begin
         return "R(" & Integer'Image (X.Tag_Val) & ")";
      end Describe;

      function Describe (X : Child) return String is
      begin
         return "C(" & Integer'Image (X.Tag_Val) & "," & Integer'Image (X.Extra) & ")";
      end Describe;

      function Make_CW (Flag : Boolean; V : Integer) return Root'Class is
      begin
         declare
            Scratch : constant String := "cw:" & Integer'Image (V) & ":ok";
            R       : Root  := (Tag_Val => V + (Scratch'Length - Scratch'Length));
            C       : Child := (Tag_Val => V, Extra => V * 3);
         begin
            if Flag then
               return C;
            else
               return R;
            end if;
         end;
      end Make_CW;
   end CW_Pkg;

   -- -------------------------------------------------------------------------
   -- 5. Deep chained string concatenation (30 terms)
   -- -------------------------------------------------------------------------
   function Deep_Concat (P : String) return String is
   begin
      return P & "01-" & P & "02-" & P & "03-" & P & "04-" & P & "05-" &
             P & "06-" & P & "07-" & P & "08-" & P & "09-" & P & "10-" &
             P & "11-" & P & "12-" & P & "13-" & P & "14-" & P & "15";
   end Deep_Concat;

   -- -------------------------------------------------------------------------
   -- 6. Concurrent Mid_Task activations allocating local access-to-task subtasks
   -- -------------------------------------------------------------------------
   protected Counter is
      procedure Inc (V : Integer);
      function Total return Integer;
   private
      Sum : Integer := 0;
   end Counter;

   protected body Counter is
      procedure Inc (V : Integer) is
      begin
         Sum := Sum + V;
      end Inc;

      function Total return Integer is
      begin
         return Sum;
      end Total;
   end Counter;

   task type Mid_Task is
      entry Start (Base : Integer);
   end Mid_Task;

   task body Mid_Task is
      task type Sub_Task is
         entry Go (Val : Integer);
      end Sub_Task;

      task body Sub_Task is
         X : Integer := 0;
      begin
         accept Go (Val : Integer) do
            X := Val;
         end Go;
         Counter.Inc (X);
      end Sub_Task;

      type Sub_Acc is access Sub_Task;
      B  : Integer := 0;
      S1 : Sub_Acc;
      S2 : Sub_Acc;
   begin
      accept Start (Base : Integer) do
         B := Base;
      end Start;
      S1 := new Sub_Task;
      S2 := new Sub_Task;
      S1.Go (B + 1);
      S2.Go (B + 2);
   end Mid_Task;

begin
   -- Test 1: Abstract "=" on private & limited private types
   declare
      P1 : constant Abs_Eq_Pkg.Priv_Handle := Abs_Eq_Pkg.Make_Priv (42);
      P2 : constant Abs_Eq_Pkg.Priv_Handle := Abs_Eq_Pkg.Make_Priv (42);
      P3 : constant Abs_Eq_Pkg.Priv_Handle := Abs_Eq_Pkg.Make_Priv (99);
      L1 : Abs_Eq_Pkg.Lim_Handle;
      L2 : Abs_Eq_Pkg.Lim_Handle;
      L3 : Abs_Eq_Pkg.Lim_Handle;
   begin
      Abs_Eq_Pkg.Init_Lim (L1, 7);
      Abs_Eq_Pkg.Init_Lim (L2, 7);
      Abs_Eq_Pkg.Init_Lim (L3, 8);
      Put_Line ("T1:" & Boolean'Image (Abs_Eq_Pkg.Same_Priv (P1, P2))
                & Boolean'Image (Abs_Eq_Pkg.Same_Priv (P1, P3))
                & Boolean'Image (Abs_Eq_Pkg.Same_Lim (L1, L2))
                & Boolean'Image (Abs_Eq_Pkg.Same_Lim (L1, L3)));
   end;

   -- Test 2: Generic formal "=" with use-visible Ada.Strings.Unbounded
   declare
      use Ada.Strings.Unbounded;
      package Str_Box is new Gen_Box (Unbounded_String);
      B : constant Str_Box.Box := (Val => To_Unbounded_String ("selfhost"));
      K1 : constant Unbounded_String := To_Unbounded_String ("self" & "host");
      K2 : constant Unbounded_String := To_Unbounded_String ("other");
   begin
      Put_Line ("T2:" & Boolean'Image (Str_Box.Matches (B, K1))
                & Boolean'Image (Str_Box.Matches (B, K2)));
   end;

   -- Test 3: Aggregate (1 => ASCII.LF) passed to overloaded Ada.Strings.Fixed.Index
   declare
      use Ada.Strings.Fixed;
      use Ada.Strings.Maps;
      Txt : constant String := "line1" & ASCII.LF & "line2" & ASCII.LF & "end";
      P1  : constant Natural := Index (Txt, (1 => ASCII.LF));
      P2  : constant Natural := Ada.Strings.Fixed.Index (Txt (P1 + 1 .. Txt'Last), (1 => ASCII.LF));
      P3  : constant Natural := Index (Txt, To_Set (ASCII.LF));
   begin
      Put_Line ("T3:" & Natural'Image (P1) & Natural'Image (P2) & Natural'Image (P3));
   end;

   -- Test 4: Secondary-stack return from declare block in double concatenation
   declare
      S_Both : constant String := Format_Pair ("alpha", 11) & "." & Format_Pair ("beta", 22);
      C_Both : constant String :=
        CW_Pkg.Describe (CW_Pkg.Make_CW (True, 7)) & "." &
        CW_Pkg.Describe (CW_Pkg.Make_CW (False, 9));
   begin
      Put_Line ("T4S:" & S_Both);
      Put_Line ("T4C:" & C_Both);
   end;

   -- Test 5: Deep chained string concatenation (30 terms)
   declare
      D : constant String := Deep_Concat ("#");
   begin
      Put_Line ("T5:" & Natural'Image (D'Length) & ":" & D);
   end;

   -- Test 6: Concurrent Mid_Task activations with frame-local access-to-task master
   declare
      M1 : Mid_Task;
      M2 : Mid_Task;
   begin
      M1.Start (10);
      M2.Start (100);
   end;
   Put_Line ("T6:" & Integer'Image (Counter.Total));
end Test_25_Selfhost_Reg;
