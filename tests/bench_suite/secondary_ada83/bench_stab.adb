-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: Stanford Anna Compiler Symbol_Table_Manager
--   (1987, Geoffrey O. Mendal, Stanford Univ Computer Systems Lab, 3,083 LOC)
--   Exercises generic scoped compiler symbol table: nested lexical scopes,
--   symbol insertion, visibility search (Find/Find_All), deletion & reclamation.

with Text_IO;
with Calendar;
with Symbol_Table_Manager;

procedure Bench_Stab is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   type Sym_Rec is record
      Name_Id : Integer := 0;
      Kind    : Integer := 0;
      Offset  : Integer := 0;
   end record;

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   procedure Sym_Copy (A_Symbol : in Sym_Rec; To_Symbol : in out Sym_Rec);
   procedure Sym_Destroy (A_Symbol : in out Sym_Rec);
   procedure Sym_Read (A_Symbol : in out Sym_Rec; From_File : in Text_IO.File_Type);
   procedure Sym_Write (A_Symbol : in Sym_Rec; To_File : in Text_IO.File_Type);
   function Sym_Equal (L, R : in Sym_Rec) return Boolean;

   package Symtab is new Symbol_Table_Manager(
      Symbol_Type => Sym_Rec,
      Copy        => Sym_Copy,
      Destroy     => Sym_Destroy,
      Read        => Sym_Read,
      Write       => Sym_Write,
      "="         => Sym_Equal);

   procedure Sym_Copy (A_Symbol : in Sym_Rec; To_Symbol : in out Sym_Rec) is
   begin
      To_Symbol := A_Symbol;
   end Sym_Copy;

   procedure Sym_Destroy (A_Symbol : in out Sym_Rec) is
   begin
      A_Symbol.Name_Id := 0;
      A_Symbol.Kind    := 0;
      A_Symbol.Offset  := 0;
   end Sym_Destroy;

   procedure Sym_Read (A_Symbol : in out Sym_Rec; From_File : in Text_IO.File_Type) is
   begin
      A_Symbol.Name_Id := 0;
   end Sym_Read;

   procedure Sym_Write (A_Symbol : in Sym_Rec; To_File : in Text_IO.File_Type) is
   begin
      null;
   end Sym_Write;

   function Sym_Equal (L, R : in Sym_Rec) return Boolean is
   begin
      return L.Name_Id = R.Name_Id;
   end Sym_Equal;

   function Run_One return Integer is
      T     : Symtab.Symbol_Table;
      Lst   : Symtab.Symbol_List;
      S     : Sym_Rec;
      Found : Sym_Rec;
      Acc   : Integer := 0;
      Seed  : Integer := 4242;
   begin
      for Round in 1 .. 14 loop
         Symtab.Initialize(T);
         -- Outer package scope
         for I in 1 .. 60 loop
            S.Name_Id := I;
            S.Kind    := 1;
            S.Offset  := I * 4 + Round;
            Symtab.Insert(S, T);
         end loop;

         -- Nested subprogram scopes with shadowing & lexical lookup
         for Sc in 1 .. 12 loop
            Symtab.Enter_Scope(T);
            for K in 1 .. 24 loop
               Seed := (Seed * 25173 + 13849) mod 65536;
               S.Name_Id := (Seed mod 90) + 1;
               S.Kind    := Sc + 1;
               S.Offset  := K * 8 + Sc;
               Symtab.Insert(S, T);
            end loop;

            -- Lexical visibility lookups across nested scopes
            for Q in 1 .. 40 loop
               S.Name_Id := ((Q * 7 + Sc * 3) mod 90) + 1;
               S.Kind    := 0;
               S.Offset  := 0;
               if Symtab.Find_All(S, T) then
                  Symtab.Find_All(S, T, Lst);
                  Acc := (Acc + Symtab.Length_Of(Lst) * 17) mod 1000000007;
                  if not Symtab.Is_Empty(Lst) then
                     Symtab.Head_Of(Lst, Found);
                     Acc := (Acc + Found.Offset + Found.Kind * 3) mod 1000000007;
                  end if;
                  Symtab.Destroy(Lst);
               end if;
            end loop;

            -- Delete a few symbols before leaving scope
            for D in 1 .. 6 loop
               S.Name_Id := (D * 11 + Sc) mod 90 + 1;
               if Symtab.Find(S, T) then
                  Symtab.Delete(S, T);
               end if;
            end loop;
            Symtab.Leave_Scope(Delete => True, Of_Table => T);
         end loop;

         Symtab.Destroy(T);
      end loop;
      return Acc;
   end Run_One;
begin
   Chk := Run_One; -- warmup
   for S in 1 .. Samples loop
      T0 := Calendar.Clock;
      Chk := Run_One;
      T1 := Calendar.Clock;
      Times(S) := Long_Float(Calendar."-"(T1, T0)) * 1000.0;
   end loop;
   for I in 2 .. Samples loop
      Tmp := Times(I);
      J := I - 1;
      while J >= 1 and then Times(J) > Tmp loop
         Times(J + 1) := Times(J);
         J := J - 1;
      end loop;
      Times(J + 1) := Tmp;
   end loop;
   Text_IO.Put("BENCH=ada_stab MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Stab;
