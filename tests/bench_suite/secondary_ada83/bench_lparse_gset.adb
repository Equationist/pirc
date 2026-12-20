-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: Richard Conn Line_Parser (1988) + TI/Booch Set_Package (1985)
--   Real SIMTEL20/PAL Ada 83 lexical command-line parser paired with Grady Booch Ch. 15
--   generic set algebra (union, intersection, difference, subset, cardinality).

with Text_IO;
with Calendar;
with Line_Parser;
with Set_Package;

procedure Bench_Lparse_Gset is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   type Sym_Range is range 0 .. 127;
   package Sym_Sets is new Set_Package(Sym_Range);
   use Sym_Sets;

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   function Run_One return Integer is
      S1, S2, S3 : Set := Null_Set;
      Acc : Integer := 0;
      Cnt : Natural;
      Cmd1 : constant String := "compile -O3 --target=aarch64-apple-darwin src/main.ada src/util.ada -o build/app";
      Cmd2 : constant String := "link --gc-sections -Llib -lruntime -lm -lpthread obj/a.o obj/b.o obj/c.o";
      Cmd3 : constant String := "verify --checks --strict --determinism unit_01 unit_02 unit_03 unit_04 unit_05";
   begin
      for Round in 1 .. 2500 loop
         if (Round mod 3) = 0 then
            Line_Parser.Initialize(Cmd1);
         elsif (Round mod 3) = 1 then
            Line_Parser.Initialize(Cmd2);
         else
            Line_Parser.Initialize(Cmd3);
         end if;

         S1 := Null_Set;
         Cnt := Line_Parser.Argc;
         for I in 0 .. Cnt - 1 loop
            declare
               Tok : constant String := Line_Parser.Argv(I);
               H   : Integer := 0;
            begin
               for K in Tok'Range loop
                  H := (H * 31 + Character'Pos(Tok(K))) mod 128;
               end loop;
               if (I mod 2) = 1 then
                  S1 := S1 + Sym_Range(H);
               else
                  S2 := S2 + Sym_Range(H);
               end if;
               Acc := (Acc + Tok'Length * 7 + H) mod 1000000007;
            end;
         end loop;

         S3 := (S1 + S2) - (S1 * S2);
         Acc := (Acc + Integer(Number_In(S3)) * 13) mod 1000000007;
         if S1 <= (S1 + S2) and then not Is_Empty(S1 + S2) then
            Acc := (Acc + Integer(Number_In(S1 * S2))) mod 1000000007;
         end if;
         S2 := S2 - S1;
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
   Text_IO.Put("BENCH=ada_lparse_gset MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Lparse_Gset;
