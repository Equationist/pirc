-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 regression test for the self-hosted compiler support library:
-- A83_Bits, A83_Strings, A83_Vectors, A83_Hash_Maps, A83_Hash_Sets, A83_OS.

with Text_IO;
with A83_Bits; use A83_Bits;
with A83_Strings; use A83_Strings;
with A83_Vectors;
with A83_Hash_Maps;
with A83_Hash_Sets;
with A83_OS;

procedure Test_A83_Support_Lib is

   Failures : Natural := 0;

   procedure Check (Cond : Boolean; Label : String) is
   begin
      if not Cond then
         Text_IO.Put_Line ("FAIL: " & Label);
         Failures := Failures + 1;
      end if;
   end Check;

   function Collide_Hash (K : Integer) return Natural is
   begin
      if K = 0 then
         return 7;
      end if;
      return 7;
   end Collide_Hash;

   function Int_Hash (K : Integer) return Natural is
      V : Long_Integer := Long_Integer (K);
   begin
      if V < 0 then
         V := -V;
      end if;
      return Natural (V mod 2_147_483_647);
   end Int_Hash;

   package Int_Vecs is new A83_Vectors (Natural, Integer);
   package Int_Maps is new A83_Hash_Maps (Integer, Integer, Collide_Hash);
   package Str_Maps is new A83_Hash_Maps
     (Unbounded_String, Integer, Hash_UString, Eq);
   package Int_Sets is new A83_Hash_Sets (Integer, Collide_Hash);
   package Fast_Maps is new A83_Hash_Maps (Integer, Integer, Int_Hash);

   procedure Test_Bits is
      Sign_Bit : constant Unsigned_64 := U64_From_Halves (16#8000_0000#, 0);
      Pos_Inf  : constant IEEE_Float_64 :=
        U64_To_F64 (U64_From_Halves (16#7FF0_0000#, 0));
      Neg_Inf  : constant IEEE_Float_64 :=
        U64_To_F64 (U64_From_Halves (16#FFF0_0000#, 0));
      NaN_Val  : constant IEEE_Float_64 :=
        U64_To_F64 (U64_From_Halves (16#7FF8_0000#, 1));
      Neg_Zero : constant IEEE_Float_64 := U64_To_F64 (Sign_Bit);
      Near_Half : constant IEEE_Float_64 :=
        U64_To_F64 (U64_From_Halves (16#3FDF_FFFF#, 16#FFFF_FFFF#));
      A, B, Q, R : Unsigned_64;
      Div0_Raised : Boolean := False;
      F_Out : IEEE_Float_64;
   begin
      -- U32_Mod on boundaries & negative Long_Integer
      Check (U32_Mod (0) = 0, "u32_mod_0");
      Check (U32_Mod (4_294_967_295) = 4_294_967_295, "u32_mod_max");
      Check (U32_Mod (4_294_967_296) = 0, "u32_mod_wrap");
      Check (U32_Mod (-1) = 4_294_967_295, "u32_mod_neg1");
      Check (U32_Mod (Long_Integer'First) = 0, "u32_mod_first");

      -- U32 bitwise & shifts
      Check (U32_And (16#F0F0_0F0F#, 16#0FF0_F00F#) = 16#00F0_000F#, "u32_and");
      Check (U32_Or (16#F000_0000#, 16#0000_000F#) = 16#F000_000F#, "u32_or");
      Check (U32_Xor (16#FFFF_FFFF#, 16#AAAA_5555#) = 16#5555_AAAA#, "u32_xor");
      Check (U32_Shl (1, 0) = 1, "u32_shl_0");
      Check (U32_Shl (1, 31) = 16#8000_0000#, "u32_shl_31");
      Check (U32_Shl (1, 32) = 0, "u32_shl_32");
      Check (U32_Shr (16#8000_0000#, 31) = 1, "u32_shr_31");
      Check (U32_Shr (16#FFFF_FFFF#, 32) = 0, "u32_shr_32");

      -- To_U64 / To_I64 round trips
      Check (To_I64 (To_U64 (0)) = 0, "i64_rt_0");
      Check (To_I64 (To_U64 (-1)) = -1, "i64_rt_neg1");
      Check (To_I64 (To_U64 (Long_Integer'First)) = Long_Integer'First, "i64_rt_first");
      Check (To_I64 (To_U64 (Long_Integer'Last)) = Long_Integer'Last, "i64_rt_last");
      Check (To_U64 (-1) = U64_Last, "u64_neg1_last");
      Check (To_U64 (Long_Integer'First) = Sign_Bit, "u64_first_signbit");

      -- Unsigned_64 arithmetic & wraparound
      Check (U64_Last + U64_One = U64_Zero, "u64_add_wrap");
      Check (U64_Zero - U64_One = U64_Last, "u64_sub_wrap");
      Check (U64_Last * U64_Last = U64_One, "u64_mul_wrap");
      Check (Shift_Left (U64_One, 63) = Sign_Bit, "u64_shl_63");
      Check (Shift_Right (Sign_Bit, 63) = U64_One, "u64_shr_63");
      Check (Shift_Left (U64_Last, 64) = U64_Zero, "u64_shl_64");
      Check (Shift_Right (U64_Last, 64) = U64_Zero, "u64_shr_64");
      Check (Shift_Left (U64_From_Halves (16#1234_5678#, 16#9ABC_DEF0#), 32) =
             U64_From_Halves (16#9ABC_DEF0#, 0), "u64_shl_32");
      Check (Shift_Right (U64_From_Halves (16#1234_5678#, 16#9ABC_DEF0#), 32) =
             U64_From_Halves (0, 16#1234_5678#), "u64_shr_32");

      -- Unsigned_64 division & mod including B >= 2**63
      A := U64_Last;
      B := Sign_Bit + To_U64 (100);
      Q := A / B;
      R := A mod B;
      Check (Q = U64_One, "u64_div_highbit_q");
      Check (Q * B + R = A and then R < B, "u64_div_highbit_r");
      Check (U64_Last / U64_Last = U64_One, "u64_div_self");
      Check (U64_Last mod U64_Last = U64_Zero, "u64_mod_self");
      Check (Sign_Bit / To_U64 (2) = U64_From_Halves (16#4000_0000#, 0), "u64_div_2");
      Check (U64_Zero < U64_One and then Sign_Bit < U64_Last, "u64_cmp");

      begin
         Q := U64_One / U64_Zero;
      exception
         when Numeric_Error | Constraint_Error =>
            Div0_Raised := True;
      end;
      Check (Div0_Raised, "u64_div_zero");

      -- Cancel_U64 & Min/Max
      A := To_U64 (420);
      B := To_U64 (168);
      Cancel_U64 (A, B);
      Check (A = To_U64 (5) and then B = To_U64 (2), "cancel_u64");
      Check (Min_Nat (3, 7) = 3 and then Max_Nat (3, 7) = 7, "minmax_nat");
      Check (Min_Int (-5, 2) = -5 and then Max_Int (-5, 2) = 2, "minmax_int");
      Check (Min_I64 (Long_Integer'First, 0) = Long_Integer'First, "min_i64");
      Check (Max_I64 (Long_Integer'First, Long_Integer'Last) = Long_Integer'Last, "max_i64");

      -- IEEE-754 finite, floor, ceiling, rounding (including NaN, Inf, -0.0, 0.5-1ulp)
      Check (Is_Finite_F64 (0.0) and then Is_Finite_F64 (Neg_Zero), "finite_zero");
      Check (not Is_Finite_F64 (Pos_Inf), "not_finite_pinf");
      Check (not Is_Finite_F64 (Neg_Inf), "not_finite_ninf");
      Check (not Is_Finite_F64 (NaN_Val), "not_finite_nan");

      Check (F64_Floor (1.9) = 1.0 and then F64_Floor (-1.1) = -2.0, "floor_basic");
      Check (F64_To_U64 (F64_Floor (Neg_Zero)) = Sign_Bit, "floor_neg0");
      Check (F64_Ceiling (1.1) = 2.0 and then F64_Ceiling (-1.9) = -1.0, "ceil_basic");
      Check (F64_To_U64 (F64_Ceiling (Neg_Zero)) = Sign_Bit, "ceil_neg0");
      Check (F64_To_U64 (F64_Ceiling (-0.5)) = Sign_Bit, "ceil_neg_half");

      Check (F64_Rounding (0.5) = 1.0 and then F64_Rounding (-0.5) = -1.0, "round_half");
      Check (F64_Rounding (Near_Half) = 0.0, "round_near_half_pos");
      Check (F64_To_U64 (F64_Rounding (-Near_Half)) = Sign_Bit, "round_near_half_neg");
      Check (F64_To_U64 (F64_Rounding (Neg_Zero)) = Sign_Bit, "round_neg0");
      F_Out := F64_Rounding (NaN_Val);
      Check (not (F_Out = F_Out), "round_nan_no_trap");
      Check (F64_Rounding (Pos_Inf) = Pos_Inf, "round_pinf");
      Check (F64_Rounding (Neg_Inf) = Neg_Inf, "round_ninf");
      Check (F64_Rounding (4503599627370496.0) = 4503599627370496.0, "round_2_52");
   end Test_Bits;

   procedure Test_Strings is
      U1, U2, U3 : Unbounded_String;
      Big_Src    : constant String := "xxabca";
      Sub        : constant String := Big_Src (3 .. 6);  -- 'First = 3, 'Last = 6, "abca"
      Pad_Src    : constant String := "zz  hi  ";
      Pad_Sub    : constant String := Pad_Src (3 .. 8);  -- 'First = 3, "  hi  "
   begin
      -- Append COW aliasing & self-append
      U1 := To_Unbounded_String ("abc");
      U2 := U1;
      Append (U1, "def");
      Append (U2, "xyz");
      Check (Eq (U1, "abcdef") and then Eq (U2, "abcxyz"), "ustr_cow_append");

      U3 := To_Unbounded_String ("1234567890");
      Append (U3, U3);
      Append (U3, U3);
      Check (Length (U3) = 40 and then Eq (U3, "1234567890123456789012345678901234567890"),
             "ustr_self_append");

      -- Distinct buffers with equal content must compare equal via Eq and have equal hash
      U1 := To_Unbounded_String ("hello");
      U2 := To_Unbounded_String ("hel") & "lo";
      Check (Eq (U1, U2), "ustr_eq_distinct");
      Check (Hash_UString (U1) = Hash_UString (U2), "ustr_hash_eq");
      Check (Hash_UString (U1) = Hash_Str ("hello"), "ustr_hash_str");

      -- Index forward & backward, including From => 1 Backward => True regression!
      Check (Index ("abca", "a") = 1, "idx_fwd_1");
      Check (Index ("abca", "a", From => 2) = 4, "idx_fwd_from2");
      Check (Index ("abca", "a", Backward => True) = 4, "idx_bwd_default");
      Check (Index ("abca", "a", From => 1, Backward => True) = 1, "idx_bwd_from1_match");
      Check (Index ("bbca", "a", From => 1, Backward => True) = 0, "idx_bwd_from1_nomatch");
      Check (Index ("abcd", "bc", From => 2, Backward => True) = 0, "idx_bwd_from2_len2");
      Check (Index ("abcd", "bc", From => 3, Backward => True) = 2, "idx_bwd_from3_len2");

      -- Non-1-based slices (Sub has 'First = 3, 'Last = 6, text = "abca")
      Check (Index (Sub, "a") = 3, "idx_slice_fwd");
      Check (Index (Sub, "a", From => 4) = 6, "idx_slice_fwd_from4");
      Check (Index (Sub, "a", Backward => True) = 6, "idx_slice_bwd");
      Check (Index (Sub, "a", From => 3, Backward => True) = 3, "idx_slice_bwd_from3");
      Check (Index (Sub, "a", From => 2, Backward => True) = 0, "idx_slice_bwd_from2");

      -- Starts_With / Ends_With with empty and non-1-based slices
      Check (Starts_With ("", ""), "sw_empty_empty");
      Check (Ends_With ("", ""), "ew_empty_empty");
      Check (Starts_With (Sub, "") and then Ends_With (Sub, ""), "sw_ew_empty_pat");
      Check (Starts_With (Sub, "ab") and then Ends_With (Sub, "ca"), "sw_ew_slice");
      Check (not Starts_With ("a", "ab") and then not Ends_With ("a", "ab"), "sw_ew_short");

      -- Trim, Count_Occ, Head, Tail, To_Lower, To_Upper
      Check (Trim ("") = "" and then Trim ("   ") = "", "trim_empty");
      Check (Trim (Pad_Sub) = "hi", "trim_slice");
      Check (Trim_Left (Pad_Sub) = "hi  " and then Trim_Right (Pad_Sub) = "  hi", "trim_lr_slice");
      Check (Count_Occ ("banana", "an") = 2 and then Count_Occ ("aaaa", "aa") = 2, "count_occ");
      Check (Head (Sub, 2) = "ab" and then Head ("x", 3, '.') = "x..", "head");
      Check (Tail (Sub, 2) = "ca" and then Tail ("x", 3, '.') = "..x", "tail");
      Check (To_Lower ("AbC!") = "abc!" and then To_Upper ("aBc!") = "ABC!", "case_conv");
   end Test_Strings;

   procedure Test_Vectors is
      V1, V2, V3 : Int_Vecs.Vector;
      Raised : Boolean := False;
   begin
      Check (Int_Vecs.Is_Empty (V1) and then Int_Vecs.Length (V1) = 0, "vec_empty");
      Check (Int_Vecs.First_Index (V1) = 0 and then Int_Vecs.Last_Index (V1) = -1, "vec_empty_idx");

      begin
         if Int_Vecs.First_Element (V1) = 0 then
            null;
         end if;
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      Check (Raised, "vec_empty_first_ce");

      -- Regression test: Delete_Last + Append on shallow-copied vector must NOT corrupt alias!
      Int_Vecs.Append (V1, 10);
      Int_Vecs.Append (V1, 20);
      Int_Vecs.Append (V1, 30);
      V2 := V1;
      Int_Vecs.Delete_Last (V2);
      Int_Vecs.Append (V2, 999);
      Check (Int_Vecs.Element (V1, 2) = 30, "vec_del_append_alias_v1");
      Check (Int_Vecs.Element (V2, 2) = 999, "vec_del_append_alias_v2");

      -- Growth across >40 items + Copy_Vector + Replace_Element
      Int_Vecs.Clear (V1);
      for I in 0 .. 49 loop
         Int_Vecs.Append (V1, I * 3);
      end loop;
      Check (Int_Vecs.Length (V1) = 50 and then Int_Vecs.Last_Index (V1) = 49, "vec_grow_50");
      Int_Vecs.Copy_Vector (V3, V1);
      Int_Vecs.Replace_Element (V3, 25, -777);
      Check (Int_Vecs.Element (V1, 25) = 75 and then Int_Vecs.Element (V3, 25) = -777, "vec_copy_rep");
   end Test_Vectors;

   procedure Test_Maps_And_Sets is
      M1, M2, O1, O2 : Int_Maps.Map;
      SM             : Str_Maps.Map;
      FM             : Fast_Maps.Map;
      Ovl            : Int_Maps.Overlay_State;
      S1, S2         : Int_Sets.Set;
      C              : Int_Maps.Cursor;
      SC             : Int_Sets.Cursor;
      Sum            : Integer := 0;
      Raised         : Boolean := False;
   begin
      -- Collision + grow + delete + re-insert stress (constant hash = 7)
      for I in 1 .. 80 loop
         Int_Maps.Include (M1, I, I * 10);
      end loop;
      Check (Int_Maps.Length (M1) = 80, "map_len_80");
      for I in 1 .. 40 loop
         Int_Maps.Delete (M1, I * 2);
      end loop;
      Check (Int_Maps.Length (M1) = 40, "map_del_half");
      for I in 1 .. 40 loop
         Check (not Int_Maps.Contains (M1, I * 2), "map_del_absent");
         Check (Int_Maps.Element (M1, I * 2 - 1) = (I * 2 - 1) * 10, "map_odd_present");
      end loop;
      for I in 1 .. 40 loop
         Int_Maps.Insert (M1, I * 2, I * 200);
      end loop;
      Check (Int_Maps.Length (M1) = 80 and then Int_Maps.Element (M1, 20) = 2000, "map_reinsert");

      -- Duplicate Insert raises Constraint_Error
      begin
         Int_Maps.Insert (M1, 20, 1);
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      Check (Raised, "map_dup_insert_ce");

      -- Copy_Map independence
      Int_Maps.Copy_Map (M2, M1);
      Int_Maps.Replace (M2, 1, -1);
      Check (Int_Maps.Element (M1, 1) = 10 and then Int_Maps.Element (M2, 1) = -1, "map_copy");

      -- Regression: Apply_Overlay called TWICE with same Overlay_State + self-overlay!
      Int_Maps.Clear (M1);
      Int_Maps.Include (M1, 1, 100);
      Int_Maps.Include (M1, 2, 200);
      Int_Maps.Include (O1, 1, 111);
      Int_Maps.Include (O1, 3, 333);
      Int_Maps.Include (O2, 1, 122);
      Int_Maps.Include (O2, 3, 344);
      Int_Maps.Include (O2, 4, 444);

      Int_Maps.Apply_Overlay (M1, O1, Ovl);
      Int_Maps.Apply_Overlay (M1, O2, Ovl);
      Int_Maps.Apply_Overlay (M1, M1, Ovl);  -- self-overlay must be safe no-op
      Check (Int_Maps.Element (M1, 1) = 122
             and then Int_Maps.Element (M1, 3) = 344
             and then Int_Maps.Element (M1, 4) = 444, "map_overlay_applied");
      Int_Maps.Restore_Overlay (M1, Ovl);
      Check (Int_Maps.Length (M1) = 2
             and then Int_Maps.Element (M1, 1) = 100
             and then Int_Maps.Element (M1, 2) = 200
             and then not Int_Maps.Contains (M1, 3)
             and then not Int_Maps.Contains (M1, 4), "map_overlay_multi_restore");

      -- Unbounded_String keyed map with distinct-buffer lookup
      Str_Maps.Include (SM, To_Unbounded_String ("alpha"), 11);
      Str_Maps.Include (SM, To_Unbounded_String ("beta"), 22);
      Check (Str_Maps.Element (SM, To_Unbounded_String ("al") & "pha") = 11, "smap_eq_key");

      -- Multi-bucket map iteration
      for I in 1 .. 50 loop
         Fast_Maps.Include (FM, I, I);
      end loop;
      declare
         FC : Fast_Maps.Cursor := Fast_Maps.First (FM);
      begin
         Sum := 0;
         while Fast_Maps.Has_Element (FC) loop
            Sum := Sum + Fast_Maps.Element (FC);
            Fast_Maps.Next (FC);
         end loop;
      end;
      Check (Sum = 1275, "fmap_iter_sum");

      -- Cursor Next on No_Element must be safe
      C := Int_Maps.No_Element;
      Int_Maps.Next (C);
      Check (not Int_Maps.Has_Element (C), "map_next_no_elem");

      -- Hash set collision + grow + delete + re-insert + copy + iterate
      for I in 1 .. 80 loop
         Int_Sets.Include (S1, I);
      end loop;
      Check (Int_Sets.Length (S1) = 80, "set_len_80");
      for I in 1 .. 40 loop
         Int_Sets.Delete (S1, I * 2);
      end loop;
      Int_Sets.Copy_Set (S2, S1);
      Int_Sets.Include (S2, 2);
      Check (not Int_Sets.Contains (S1, 2) and then Int_Sets.Contains (S2, 2), "set_copy");
      SC := Int_Sets.First (S1);
      Sum := 0;
      while Int_Sets.Has_Element (SC) loop
         Sum := Sum + Int_Sets.Element (SC);
         Int_Sets.Next (SC);
      end loop;
      Check (Sum = 1600, "set_iter_odd_sum");
   end Test_Maps_And_Sets;

   procedure Test_OS is
      Base_U : Unbounded_String;
      Sub_D  : Unbounded_String;
      F_Path : Unbounded_String;
      E_Path : Unbounded_String;
      Src_S  : constant String := "XXhello_a83_osYY";
      Slice  : constant String := Src_S (3 .. 14);  -- non-1-based slice: "hello_a83_os"
      F      : Text_IO.File_Type;
      Buf    : String (1 .. 64);
      Last   : Natural := 0;
   begin
      if A83_OS.Argument_Count < 1 then
         return;
      end if;
      Base_U := To_Unbounded_String (A83_OS.Argument (1));
      Sub_D  := Base_U & "/sub_a/sub_b";
      F_Path := Sub_D & "/out.txt";
      E_Path := Sub_D & "/empty.txt";

      A83_OS.Create_Path (To_String (Sub_D));
      Check (A83_OS.Exists (To_String (Sub_D)), "os_mkdir_p_exists");
      Check (not A83_OS.Exists (To_String (F_Path)), "os_not_exists_yet");

      -- Write non-1-based slice & read back via Text_IO
      A83_OS.Write_File (To_String (F_Path), Slice);
      Check (A83_OS.Exists (To_String (F_Path)), "os_write_exists");
      Text_IO.Open (F, Text_IO.In_File, To_String (F_Path));
      Text_IO.Get_Line (F, Buf, Last);
      Text_IO.Close (F);
      Check (Last = 12 and then Buf (1 .. Last) = "hello_a83_os", "os_write_slice_readback");

      -- Write empty file
      A83_OS.Write_File (To_String (E_Path), "");
      Check (A83_OS.Exists (To_String (E_Path)), "os_write_empty_exists");
   end Test_OS;

begin
   Test_Bits;
   Test_Strings;
   Test_Vectors;
   Test_Maps_And_Sets;
   Test_OS;

   if Failures = 0 then
      Text_IO.Put_Line ("A83_SUPPORT_LIB_OK");
   else
      Text_IO.Put_Line ("A83_SUPPORT_LIB_FAIL:" & Natural'Image (Failures));
      A83_OS.Set_Exit_Status (A83_OS.Failure);
   end if;
end Test_A83_Support_Lib;
