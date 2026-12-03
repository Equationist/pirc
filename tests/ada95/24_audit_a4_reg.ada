-- Regression test for Track Fix_A4_ada (Ada 95 frontend audit fixes):
--  1. Nested while/for loops must poll ATC/abort (with atomic @__ada_atc_active)
--  2. Ensure_Master_Runs_First_On_Unwind when Use_Fin = False (task + SS)
--  3. Block_May_Use_SS covers array logical ops, Wide_Value, packed conv, tagged dispatch, deep AST
--  4. 64-bit modular array indexing/slicing (unsigned i64 cmp) & overflow-checked array sizing
--  5. Float range-check elision: preserve explicit constrained float subtypes, 4-ULP f64, Inf/NaN

with Ada.Text_IO; use Ada.Text_IO;

procedure Test_Audit_A4_Reg is
   Failures : Natural := 0;

   procedure Check (Cond : Boolean; Name : String) is
   begin
      if not Cond then
         Put_Line ("FAIL: " & Name);
         Failures := Failures + 1;
      end if;
   end Check;

   -- =========================================================================
   -- 1. Nested while/for loops inside ATC select-then-abort
   -- =========================================================================
   procedure Test_Nested_Loop_ATC is
      Keep    : Boolean := True;
      pragma Volatile (Keep);
      Sum     : Long_Long_Integer := 0;
      pragma Volatile (Sum);
      Aborted : Boolean := False;
   begin
      -- 1a. Inner while loop nested inside outer for loop
      Aborted := False;
      select
         delay 0.05;
         Aborted := True;
      then abort
         for I in 1 .. 10 loop
            while Keep loop
               Sum := Sum + 1;
               if Sum mod 1_000_000 = 0 then
                  delay 0.001;
               end if;
            end loop;
         end loop;
      end select;
      Check (Aborted, "ATC_nested_while_in_for");

      -- 1b. Large inner for loop nested inside small outer for loop
      Aborted := False;
      select
         delay 0.05;
         Aborted := True;
      then abort
         for I in 1 .. 2 loop
            for J in 1 .. 2_000_000_000 loop
               Sum := Sum + Long_Long_Integer (I + J);
               if J mod 1_000_000 = 0 then
                  delay 0.001;
               end if;
            end loop;
         end loop;
      end select;
      Check (Aborted, "ATC_large_for_in_small_for");
   end Test_Nested_Loop_ATC;

   -- =========================================================================
   -- 2. Task + Secondary Stack with Use_Fin = False (no local controlled/protected)
   -- =========================================================================
   procedure Test_Master_SS_No_Fin is
      function Make_Tag (N : Integer) return String is
      begin
         if N = 1 then
            return "hello_ss_task_safe";
         else
            return "other";
         end if;
      end Make_Tag;

      Observed_OK : Boolean := False;
      pragma Volatile (Observed_OK);
   begin
      declare
         S : constant String := Make_Tag (1) & "_ok";
         task Worker;
         task body Worker is
         begin
            delay 0.03;
            if S = "hello_ss_task_safe_ok" then
               Observed_OK := True;
            end if;
         end Worker;
      begin
         null;
      end;
      Check (Observed_OK, "Master_waits_before_SS_release_no_fin");
   end Test_Master_SS_No_Fin;

   -- =========================================================================
   -- 3. Block_May_Use_SS completeness (no SS leak across repeated calls)
   -- =========================================================================
   type Bool_Arr is array (1 .. 64) of Boolean;
   type Packed_Bool_Arr is array (1 .. 64) of Boolean;
   pragma Pack (Packed_Bool_Arr);

   package Tagged_SS is
      type Root is tagged record
         V : Integer := 0;
      end record;
      function Make (X : Root) return Root;

      type Child is new Root with record
         W : Integer := 0;
      end record;
      function Make (X : Child) return Child;
   end Tagged_SS;

   package body Tagged_SS is
      function Make (X : Root) return Root is
      begin
         return (V => X.V + 1);
      end Make;

      function Make (X : Child) return Child is
      begin
         return (V => X.V + 2, W => X.W + 3);
      end Make;
   end Tagged_SS;

   procedure Do_Array_Logical (A, B : Bool_Arr; Out_Val : out Boolean) is
      C : Bool_Arr;
   begin
      C := A and B;
      Out_Val := C (1);
   end Do_Array_Logical;

   procedure Do_Wide_Value (W : Wide_String; Out_Val : out Integer) is
   begin
      Out_Val := Integer'Wide_Value (W);
   end Do_Wide_Value;

   procedure Do_Packed_Conv (P : Packed_Bool_Arr; Out_Val : out Boolean) is
      U : Bool_Arr;
   begin
      U := Bool_Arr (P);
      Out_Val := U (64);
   end Do_Packed_Conv;

   procedure Do_Dispatch_Ret (X : Tagged_SS.Root'Class; Out_Val : out Integer) is
      function Read_V (R : Tagged_SS.Root'Class) return Integer is
      begin
         return R.V;
      end Read_V;
   begin
      Out_Val := Read_V (Tagged_SS.Make (X));
   end Do_Dispatch_Ret;

   procedure Test_SS_No_Leak is
      A   : constant Bool_Arr := (others => True);
      B   : constant Bool_Arr := (1 => True, others => False);
      P   : constant Packed_Bool_Arr := (64 => True, others => False);
      W   : constant Wide_String := "42";
      C   : constant Tagged_SS.Child := (V => 10, W => 20);
      BV  : Boolean := False;
      IV  : Integer := 0;
      OK  : Boolean := True;
   begin
      for I in 1 .. 4000 loop
         Do_Array_Logical (A, B, BV);
         if not BV then OK := False; end if;
         Do_Wide_Value (W, IV);
         if IV /= 42 then OK := False; end if;
         Do_Packed_Conv (P, BV);
         if not BV then OK := False; end if;
         Do_Dispatch_Ret (C, IV);
         if IV /= 12 then OK := False; end if;
      end loop;
      Check (OK, "SS_reclaimed_for_all_alloc_sites");
   end Test_SS_No_Leak;

   -- =========================================================================
   -- 4. 64-bit modular array indexing/slicing & overflow-checked array sizing
   -- =========================================================================
   procedure Test_U64_Arrays_And_Size_Overflow is
      type U64 is mod 2**64;
      Half : constant U64 := 2**63;
      type U64_Uncon is array (U64 range <>) of Integer;
      subtype U64_Arr is U64_Uncon (Half - 2 .. Half + 2);
      X : U64_Arr := (others => 0);

      procedure Check_OOB_Idx (Idx : U64; Name : String) is
         Caught : Boolean := False;
         Dummy  : Integer := 0;
      begin
         begin
            Dummy := X (Idx);
         exception
            when Constraint_Error =>
               Caught := True;
         end;
         Check (Caught and then Dummy = 0, Name);
      end Check_OOB_Idx;

      procedure Check_OOB_Slice (Lo, Hi : U64; Name : String) is
         Caught : Boolean := False;
         Len    : Integer := 0;
      begin
         begin
            Len := X (Lo .. Hi)'Length;
         exception
            when Constraint_Error =>
               Caught := True;
         end;
         Check (Caught and then Len = 0, Name);
      end Check_OOB_Slice;
   begin
      Check (X'Length = 5, "U64_arr_length");
      Check (X'First = Half - 2, "U64_arr_first");
      Check (X'Last = Half + 2, "U64_arr_last");

      X (Half - 2) := 10;
      X (Half - 1) := 20;
      X (Half)     := 30;
      X (Half + 1) := 40;
      X (Half + 2) := 50;

      Check (X (Half - 2) = 10 and then X (Half - 1) = 20 and then X (Half) = 30
             and then X (Half + 1) = 40 and then X (Half + 2) = 50,
             "U64_arr_indexing_across_2p63");

      Check_OOB_Idx (Half - 3, "U64_arr_oob_lo");
      Check_OOB_Idx (Half + 3, "U64_arr_oob_hi");

      declare
         S : constant U64_Uncon := X (Half - 1 .. Half + 1);
      begin
         Check (S'Length = 3 and then S (Half - 1) = 20 and then S (Half) = 30
                and then S (Half + 1) = 40,
                "U64_arr_slice_across_2p63");
      end;

      Check (X (Half + 1 .. Half - 1)'Length = 0, "U64_arr_null_slice");
      Check_OOB_Slice (Half - 1, Half + 3, "U64_arr_oob_slice");

      -- Overflow-checked array sizing (2D mul overflow & 1D full LLI range -> Storage_Error; super-null OK)
      declare
         type Mat is array (Long_Long_Integer range <>, Long_Long_Integer range <>) of Integer;
         type Mat_Acc is access Mat;
         type Big1D is array (Long_Long_Integer range <>) of Integer;
         type Big1D_Acc is access Big1D;
         N : Long_Long_Integer := 2**30 + 1;
         pragma Volatile (N);
         Caught_2D : Boolean := False;
         Caught_1D : Boolean := False;
         Super_OK  : Boolean := False;
      begin
         begin
            declare
               P : constant Mat_Acc := new Mat (1 .. N, 1 .. N);
            begin
               Put_Line ("UNEXPECTED:" & Integer'Image (P (1, 1)));
            end;
         exception
            when Storage_Error =>
               Caught_2D := True;
         end;
         Check (Caught_2D, "Array_size_2D_mul_overflow_raises_Storage_Error");

         begin
            declare
               P : constant Big1D_Acc := new Big1D (Long_Long_Integer'First .. Long_Long_Integer'Last);
            begin
               Put_Line ("UNEXPECTED:" & Integer'Image (P (0)));
            end;
         exception
            when Storage_Error =>
               Caught_1D := True;
         end;
         Check (Caught_1D, "Array_size_1D_span_overflow_raises_Storage_Error");

         declare
            SN : Mat (1 .. N, 5 .. 1);
         begin
            Super_OK := (SN'Length (2) = 0);
         end;
         Check (Super_OK, "Array_size_super_null_succeeds");
      end;
   end Test_U64_Arrays_And_Size_Overflow;

   -- =========================================================================
   -- 5. Float range-check elision: 4-ULP narrow f64, inherited subtype/derived, Inf/NaN
   -- =========================================================================
   procedure Test_Float_Range_Checks is
      subtype Narrow_F64 is Long_Float range -1.797693134862315E+308 .. 1.797693134862315E+308;
      subtype Narrow_Sub is Narrow_F64;
      type Narrow_Der is new Narrow_F64;

      subtype Finite_F32 is Float range Float'First .. Float'Last;
      subtype Finite_F32_Sub is Finite_F32;

      LF_Max : Long_Float := Long_Float'Last;
      pragma Volatile (LF_Max);
      Zero_F : Float := 0.0;
      pragma Volatile (Zero_F);
      One_F  : Float := 1.0;
      pragma Volatile (One_F);

      Caught : Boolean;
   begin
      Caught := False;
      begin
         declare
            X : Narrow_F64 := LF_Max;
         begin
            if X = 0.0 then null; end if;
         end;
      exception
         when Constraint_Error => Caught := True;
      end;
      Check (Caught, "Float_Narrow_F64_4ULP");

      Caught := False;
      begin
         declare
            X : Narrow_Sub := LF_Max;
         begin
            if X = 0.0 then null; end if;
         end;
      exception
         when Constraint_Error => Caught := True;
      end;
      Check (Caught, "Float_Narrow_Sub_4ULP");

      Caught := False;
      begin
         declare
            X : Narrow_Der := Narrow_Der (LF_Max);
         begin
            if X = 0.0 then null; end if;
         end;
      exception
         when Constraint_Error => Caught := True;
      end;
      Check (Caught, "Float_Narrow_Der_4ULP");

      Caught := False;
      begin
         declare
            Inf : constant Float := One_F / Zero_F;
            X   : Finite_F32 := Inf;
         begin
            if X = 0.0 then null; end if;
         end;
      exception
         when Constraint_Error => Caught := True;
      end;
      Check (Caught, "Float_Finite_F32_Inf");

      Caught := False;
      begin
         declare
            Nan_V : constant Float := Zero_F / Zero_F;
            X     : Finite_F32_Sub := Nan_V;
         begin
            if X = 0.0 then null; end if;
         end;
      exception
         when Constraint_Error => Caught := True;
      end;
      Check (Caught, "Float_Finite_F32_Sub_NaN");
   end Test_Float_Range_Checks;

begin
   Test_Nested_Loop_ATC;
   Test_Master_SS_No_Fin;
   Test_SS_No_Leak;
   Test_U64_Arrays_And_Size_Overflow;
   Test_Float_Range_Checks;

   if Failures = 0 then
      Put_Line ("PASS: 24_audit_a4_reg");
   else
      Put_Line ("FAILURES:" & Natural'Image (Failures));
   end if;
end Test_Audit_A4_Reg;
