-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: MIT
--
-- Secondary Ada 83 Benchmark: Kalle Utilities Library (1994-1995, W. Molostoff)
--   Real Ada 83 generic balanced AVL tree (b_tree_avl), generic double-ended
--   queue (deque_types), and generic packed enumeration bitset (boolean_set).

with Text_IO;
with Calendar;
with B_Tree_Avl;
with Deque_Types;
with Boolean_Set;

procedure Bench_Kalle is
   package Int_IO is new Text_IO.Integer_IO(Integer);
   package Flt_IO is new Text_IO.Float_IO(Long_Float);

   package Int_Avl is new B_Tree_Avl(
      Item_Type => Integer,
      Data_Type => Integer);

   package Int_Deques is new Deque_Types.Deques(
      Element        => Integer,
      Default_Length => 512);

   type Tag_Enum is range 0 .. 63;
   package Tag_Sets is new Boolean_Set(Tag_Enum);
   use Tag_Sets;

   Samples : constant Integer := 5;
   type Time_Arr is array (1 .. Samples) of Long_Float;
   Times : Time_Arr;
   T0, T1 : Calendar.Time;
   Chk : Integer := 0;
   Tmp : Long_Float;
   J : Integer;

   function Run_One return Integer is
      T    : Int_Avl.Tree_Type;
      K, V : Integer := 0;
      Ok   : Boolean;
      Dq   : Int_Deques.Object(Width => 512);
      Acc  : Integer := 0;
      S1, S2, S3 : Boolset := (others => False);
   begin
      -- 1. Generic balanced AVL tree (b_tree_avl): insert, modify, ordered scan, delete
      for Round in 1 .. 10 loop
         for I in 1 .. 400 loop
            K := (I * 73 + Round * 17) mod 397;
            Int_Avl.Insert(T, K, I * 5 + Round);
         end loop;
         for I in 1 .. 100 loop
            K := (I * 29 + Round * 11) mod 397;
            Int_Avl.Modify(T, K, I * 7, Ok);
            if Ok then
               Acc := (Acc + K) mod 100000007;
            end if;
         end loop;
         Int_Avl.Get_First(T, K, V, Ok);
         while Ok loop
            Acc := (Acc + K + V) mod 100000007;
            Int_Avl.Get_Gt(T, K, V, Ok);
         end loop;
         for I in 1 .. 150 loop
            K := (I * 19 + Round * 3) mod 397;
            Int_Avl.Delete(T, K, V, Ok);
            if Ok then
               Acc := (Acc + V) mod 100000007;
            end if;
         end loop;
         Int_Avl.Delete(T);
      end loop;

      -- 2. Generic double-ended queue push/pop/index/update stress
      for Round in 1 .. 250 loop
         for I in 1 .. 320 loop
            Int_Deques.Append(Dq, (I * 13 + Round * 7) mod 10000);
         end loop;
         for I in 1 .. 160 loop
            V := Int_Deques.Value(Dq, Deque_Types.Left_Edge);
            Int_Deques.Update(Dq, V + 3, Deque_Types.Left_Edge);
            Int_Deques.Update(Dq, V + 5, Deque_Types.Right_Edge);
            Acc := (Acc + V) mod 100000007;
         end loop;
         for I in 1 .. 320 loop
            Int_Deques.Discard(Dq, V);
            Acc := (Acc + V) mod 100000007;
         end loop;
      end loop;

      -- 3. Generic enumeration packed boolset algebra
      for I in 0 .. 15000 loop
         S1 := S1 or Tag_Enum(I mod 64);
         S2 := S2 or Tag_Enum((I * 7 + 3) mod 64);
         S3 := (S1 and S2) xor (S1 or S2);
         if S3(Tag_Enum((I * 3) mod 64)) then
            Acc := (Acc + 1) mod 100000007;
         end if;
         if (I mod 64) = 63 then
            S1 := (others => False);
            S2 := (others => False);
         end if;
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
   Text_IO.Put("BENCH=ada_kalle MEDIAN_MS=");
   Flt_IO.Put(Times((Samples + 1) / 2), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" MIN_MS=");
   Flt_IO.Put(Times(1), Fore => 1, Aft => 3, Exp => 0);
   Text_IO.Put(" CHK=");
   Int_IO.Put(Chk, Width => 1);
   Text_IO.New_Line;
end Bench_Kalle;
