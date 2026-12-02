-- Regression tests for Wave 1 ISO/IEC 8652:1995 (Ada 95 LRM) Conformance Audit
with Ada.Text_IO;
with Ada.Calendar;
with Ada.Exceptions;
with Ada.Numerics;
with Ada.Numerics.Elementary_Functions;
with Ada.Streams.Stream_IO;
with Ada.Strings.Maps;
with Ada.Strings.Maps.Constants;
with Ada.Strings.Fixed;
with System;

procedure Test_22_Lrm_Audit_W1_Reg is
   use Ada.Text_IO;
   package SIO renames Ada.Streams.Stream_IO;

   -- 1. Mode-conformant renaming-as-body before freeze (RM 8.5.4(5))
   package Rename_Body_Pkg is
      function Double_It (X : Integer) return Integer;
      function Impl_Double (Y : Integer := 99) return Integer;
   end Rename_Body_Pkg;

   package body Rename_Body_Pkg is
      function Impl_Double (Y : Integer := 99) return Integer is
      begin
         return Y * 2;
      end Impl_Double;
      function Double_It (X : Integer) return Integer renames Impl_Double;
   end Rename_Body_Pkg;

   -- 2. Access discriminant on private type + full completion (RM 7.3(12))
   package Acc_Disc_Pkg is
      type Lim (P : access Integer) is limited private;
      function Read_Val (X : Lim) return Integer;
   private
      type Lim (P : access Integer) is limited record
         Tag_V : Integer := 7;
      end record;
   end Acc_Disc_Pkg;

   package body Acc_Disc_Pkg is
      function Read_Val (X : Lim) return Integer is
      begin
         return X.P.all + X.Tag_V;
      end Read_Val;
   end Acc_Disc_Pkg;

   -- 3. Generic body contract model: deriving from formal type in body (RM 12.3(11))
   generic
      type T is range <>;
   package Gen_Contract_Pkg is
      function Bump (X : T) return T;
   end Gen_Contract_Pkg;

   package body Gen_Contract_Pkg is
      type Local_Der is new T;
      function Bump (X : T) return T is
         V : constant Local_Der := Local_Der (X) + 1;
      begin
         return T (V);
      end Bump;
   end Gen_Contract_Pkg;

   type My_Int is new Integer range -100 .. 100;
   package My_Contract is new Gen_Contract_Pkg (My_Int);

   -- 4. Exception_Name inside generic instance (RM 11.4.1(12))
   generic
   package Gen_Exc_Pkg is
      My_E : exception;
      function Get_Name return String;
   end Gen_Exc_Pkg;

   package body Gen_Exc_Pkg is
      function Get_Name return String is
      begin
         return Ada.Exceptions.Exception_Name (My_E'Identity);
      end Get_Name;
   end Gen_Exc_Pkg;

   package Inst_Exc is new Gen_Exc_Pkg;

   -- 5. Named access `out` parameter initialized from actual on entry (RM 6.4.1(13))
   type Int_Acc is access all Integer;
   procedure Check_Out_Access (P : out Int_Acc; Seen_Val : out Integer) is
   begin
      if P /= null then
         Seen_Val := P.all;
      else
         Seen_Val := -1;
      end if;
   end Check_Out_Access;

   -- 6. Bit_Order attribute (RM 13.5.3)
   type Packed_Rec is record
      A : Integer;
   end record;
   for Packed_Rec'Bit_Order use System.Default_Bit_Order;

   -- 7. Secondary stack chunk growth helper (> 64 KB return)
   function Make_Big_Str (N : Positive; C : Character) return String is
      S : String (1 .. N) := (others => C);
   begin
      return S;
   end Make_Big_Str;

   -- 8. Nested task master shutdown stress (Master_Leave UAF regression)
   task type Leaf_Task is
      entry Ping;
   end Leaf_Task;
   task body Leaf_Task is
   begin
      select
         accept Ping;
      or
         terminate;
      end select;
   end Leaf_Task;

   task type Mid_Task;
   task body Mid_Task is
      type Leaf_Acc is access Leaf_Task;
      A : Leaf_Acc := new Leaf_Task;
      B : Leaf_Acc := new Leaf_Task;
   begin
      A.Ping;
      B.Ping;
   end Mid_Task;

   package Flt_IO is new Ada.Text_IO.Float_IO (Float);

   Target_Int : aliased Integer := 35;
   Out_P      : Int_Acc := Target_Int'Access;
   Seen_Val   : Integer := 0;
   use type System.Bit_Order;
   Use_Order  : constant Boolean := (Packed_Rec'Bit_Order = System.Default_Bit_Order);
begin
   -- Test 1: Ada.Strings.Maps.Constants real tables
   declare
      use Ada.Strings.Maps;
      use Ada.Strings.Maps.Constants;
      use Ada.Strings.Fixed;
      S4_In : constant String := (1 => Character'Val (16#C0#), 2 => 'a');
      S1 : constant String := Translate ("Hello, World!", Upper_Case_Map);
      S2 : constant String := Translate ("Hello, World!", Lower_Case_Map);
      S3 : constant String := Translate ("AbC", Identity);
      S4 : constant String := Translate (S4_In, Basic_Map);
   begin
      Put_Line ("MAPS_UP=" & S1);
      Put_Line ("MAPS_LO=" & S2);
      Put_Line ("MAPS_ID=" & S3);
      Put_Line ("MAPS_BASIC=" & S4);
      Put_Line ("MAPS_DOM_LEN=" & Integer'Image (To_Domain (Identity)'Length));
   end;

   -- Test 2: Calendar.Time_Of upper bound (Year_Number'Last-12-31 86400.0 -> Time_Error)
   declare
      T : Ada.Calendar.Time;
      Got_Err : Boolean := False;
   begin
      begin
         T := Ada.Calendar.Time_Of (Ada.Calendar.Year_Number'Last, 12, 31, 86_400.0);
         if Ada.Calendar.Year (T) = Ada.Calendar.Year_Number'Last then
            Got_Err := False;
         end if;
      exception
         when Ada.Calendar.Time_Error =>
            Got_Err := True;
      end;
      Put_Line ("CAL_UPPER=" & Boolean'Image (Got_Err));
   end;

   -- Test 3: Log (0.0, 1.0) raises Argument_Error before Constraint_Error (RM A.5.1(38))
   declare
      X : Float;
      Res : Integer := 0;
   begin
      begin
         X := Ada.Numerics.Elementary_Functions.Log (0.0, 1.0);
         if X > 0.0 then Res := 9; end if;
      exception
         when Ada.Numerics.Argument_Error => Res := 1;
         when Constraint_Error            => Res := 2;
      end;
      Put_Line ("LOG_ERR=" & Integer'Image (Res));
   end;

   -- Test 4: Float_IO.Get delimiter stop & trailing blanks
   declare
      F1, F2 : Float;
      L1, L2 : Positive;
   begin
      Flt_IO.Get ("1.5,2.5", F1, L1);
      Flt_IO.Get ("  3.25   ", F2, L2);
      Put_Line ("FLT_L1=" & Integer'Image (L1) & " F1=" & Integer'Image (Integer (F1 * 10.0)));
      Put_Line ("FLT_L2=" & Integer'Image (L2) & " F2=" & Integer'Image (Integer (F2 * 100.0)));
   end;

   -- Test 5: Stream_IO.Set_Mode (Out -> Append -> In, preserving position without truncating)
   declare
      use type SIO.Positive_Count;
      F : SIO.File_Type;
      S : SIO.Stream_Access;
      V1, V2 : Integer := 0;
   begin
      SIO.Create (F, SIO.Out_File, "/tmp/ada95_w1_sio_test.bin");
      S := SIO.Stream (F);
      Integer'Write (S, 111);
      SIO.Set_Mode (F, SIO.Append_File);
      S := SIO.Stream (F);
      Integer'Write (S, 222);
      SIO.Set_Mode (F, SIO.In_File);
      Put_Line ("SIO_POS_KEPT=" & Boolean'Image (SIO.Index (F) > 1));
      SIO.Set_Index (F, 1);
      S := SIO.Stream (F);
      Integer'Read (S, V1);
      Integer'Read (S, V2);
      SIO.Delete (F);
      Put_Line ("SIO_MODE=" & Integer'Image (V1) & "," & Integer'Image (V2));
   end;

   -- Test 6: Rename-as-body, access discriminant completion, generic body contract, Bit_Order
   declare
      L : Acc_Disc_Pkg.Lim (Target_Int'Access);
   begin
      Put_Line ("RENAME_BODY=" & Integer'Image (Rename_Body_Pkg.Double_It (21)));
      Put_Line ("ACC_DISC=" & Integer'Image (Acc_Disc_Pkg.Read_Val (L)));
      Put_Line ("GEN_CONTRACT=" & My_Int'Image (My_Contract.Bump (41)));
      Put_Line ("BIT_ORDER=" & Boolean'Image (Use_Order));
   end;

   -- Test 7: Exception_Name in generic instance and named block
   Blk : declare
      Blk_E : exception;
   begin
      Put_Line ("EXC_INST=" & Inst_Exc.Get_Name);
      Put_Line ("EXC_BLK=" & Ada.Exceptions.Exception_Name (Blk_E'Identity));
   end Blk;

   -- Test 8: Out named access param initialized from actual (RM 6.4.1(13))
   Check_Out_Access (Out_P, Seen_Val);
   Put_Line ("OUT_ACC_VAL=" & Integer'Image (Seen_Val));

   -- Test 9: Secondary stack chunk growth (> 128 KB)
   declare
      Tot : Integer := 0;
   begin
      for I in 1 .. 4 loop
         declare
            Big : constant String := Make_Big_Str (40_000, 'Z');
         begin
            if Big (1) = 'Z' and then Big (40_000) = 'Z' then
               Tot := Tot + Big'Length;
            end if;
         end;
      end loop;
      Put_Line ("SS_BIG=" & Integer'Image (Tot));
   end;

   -- Test 12: Nested task master shutdown
   for Round in 1 .. 5 loop
      declare
         M1, M2 : Mid_Task;
      begin
         null;
      end;
   end loop;
   Put_Line ("MASTER_NEST=OK");
end Test_22_Lrm_Audit_W1_Reg;
