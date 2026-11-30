-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
-- Adversarial regression tests for Ada 83 Chapters 13-14:
-- Representation clauses, System/Unchecked/Interface, and I/O (19 bugs):
--   13_1_5-02, 13_1_5-03, 13_1_5-05, 13_1_5-07, 13_1_5-08,
--   13_10_2_uc_unpacked_bool_array, 13_7_2_rtl_generic_subp_address,
--   13_9_pragma_interface_c_struct_ret, 13_9_pragma_interface_overloaded,
--   13_3_13_10_2_enum_rep_in_memory_and_composites,
--   14_1_2_seq_dir_io-B1, 14_1_2_seq_dir_io-B2, 14_1_2_seq_dir_io-B3,
--   14_1_2_seq_dir_io-B4, 14_1_2_seq_dir_io-B5,
--   14_3_8_append_exp_stack_overflow, 14_3_6_empty_file_phantom_line,
--   14_3_8_fixed_io_f64_precision_loss, 14_3_8_based_real_scale_overflow.

with System; use System;
with Unchecked_Conversion;
with Unchecked_Deallocation;
with Sequential_IO;
with Direct_IO;
with Text_IO; use Text_IO;

procedure Adv_39_Ch13_14_Rep_Io is
   Failed : Boolean := False;

   procedure Fail (Msg : String) is
   begin
      Put_Line ("FAIL: " & Msg);
      Failed := True;
   end Fail;

   -- 1. [13_1_5-02] Enum rep codes stored in memory & composite UC
   procedure Test_13_1_5_02 is
      type Color is (Red, Green, Blue);
      for Color use (Red => 1, Green => 5, Blue => 100);
      type U8 is range 0 .. 255;
      for U8'Size use 8;
      type Rec is record
         C : Color;
      end record;
      function To_U8 is new Unchecked_Conversion (Rec, U8);
      X   : Color := Blue;
      Raw : U8;
      for Raw use at X'Address;
      R   : Rec := (C => Blue);
      V   : U8;
   begin
      V := To_U8 (R);
      if Raw /= 100 or else V /= 100 then
         Fail ("13_1_5-02: Raw=" & U8'Image (Raw) & " UC=" & U8'Image (V));
      end if;
   end Test_13_1_5_02;

   -- 2. [13_1_5-03] Record component clause > 64 bits preserves adjacent bitfield
   procedure Test_13_1_5_03 is
      type Wide_Rec is record
         Flag : Boolean;
         Val  : Integer;
      end record;
      for Wide_Rec use record
         Flag at 0 range 0 .. 0;
         Val  at 0 range 1 .. 72;
      end record;
      W : Wide_Rec := (Flag => True, Val => 42);
   begin
      if W.Flag /= True or else W.Val /= 42 then
         Fail ("13_1_5-03: init Flag=" & Boolean'Image (W.Flag) &
               " Val=" & Integer'Image (W.Val));
      end if;
      W.Val := 12345;
      if W.Flag /= True or else W.Val /= 12345 then
         Fail ("13_1_5-03: after write Flag=" & Boolean'Image (W.Flag) &
               " Val=" & Integer'Image (W.Val));
      end if;
   end Test_13_1_5_03;

   -- 3. [13_1_5-05] Local access type 'Storage_Size isolated across recursion
   procedure Test_13_1_5_05 is
      Got_SE : Boolean := False;

      procedure Recurse (Depth : Integer) is
         type P is access Integer;
         for P'Storage_Size use 16;
         A, B, C, D, E : P;
      begin
         if Depth = 0 then
            return;
         end if;
         A := new Integer'(1);
         B := new Integer'(2);
         C := new Integer'(3);
         D := new Integer'(4);
         Recurse (0);
         E := new Integer'(5);
         if A.all + B.all + C.all + D.all + E.all = 0 then
            null;
         end if;
      exception
         when Storage_Error =>
            Got_SE := True;
      end Recurse;
   begin
      Recurse (1);
      if not Got_SE then
         Fail ("13_1_5-05: expected Storage_Error after recursive call");
      end if;
   end Test_13_1_5_05;

   -- 4. [13_1_5-07] 'Size on object renaming of record bitfield
   procedure Test_13_1_5_07 is
      type S12 is range -2048 .. 2047;
      type Rec is record
         B : S12;
      end record;
      for Rec use record
         B at 0 range 2 .. 13;
      end record;
      R  : Rec := (B => -100);
      RB : S12 renames R.B;
   begin
      if R.B'Size /= 12 or else RB'Size /= 12 or else RB /= -100 then
         Fail ("13_1_5-07: R.B'Size=" & Integer'Image (R.B'Size) &
               " RB'Size=" & Integer'Image (RB'Size));
      end if;
   end Test_13_1_5_07;

   -- 5. [13_1_5-08] Negative runtime 'Storage_Size raises Storage_Error
   procedure Test_13_1_5_08 is
      N      : Integer := -10;
      Got_SE : Boolean := False;
   begin
      begin
         declare
            type P is access Integer;
            for P'Storage_Size use N;
            X : Integer := P'Storage_Size;
         begin
            if X < 0 then
               null;
            end if;
         end;
      exception
         when Storage_Error =>
            Got_SE := True;
      end;
      if not Got_SE then
         Fail ("13_1_5-08: expected Storage_Error on negative 'Storage_Size");
      end if;
   end Test_13_1_5_08;

   -- 6. [13_10_2_uc_unpacked_bool_array] Unpacked Boolean array UC preserves bytes
   procedure Test_13_10_2_Uc_Bool_Arr is
      type Bool4 is array (1 .. 4) of Boolean;
      type Byte4 is array (1 .. 4) of Character;
      function B4_To_Ch4 is new Unchecked_Conversion (Bool4, Byte4);
      function B4_To_Int is new Unchecked_Conversion (Bool4, Integer);
      B   : Bool4 := (True, False, True, False);
      Raw : Byte4;
      for Raw use at B'Address;
      C   : Byte4 := B4_To_Ch4 (B);
      I   : Integer := B4_To_Int (B);
   begin
      if Bool4'Size /= 32
        or else Character'Pos (Raw (1)) /= 1
        or else Character'Pos (Raw (2)) /= 0
        or else Character'Pos (Raw (3)) /= 1
        or else Character'Pos (Raw (4)) /= 0
        or else Character'Pos (C (1)) /= 1
        or else Character'Pos (C (2)) /= 0
        or else Character'Pos (C (3)) /= 1
        or else Character'Pos (C (4)) /= 0
        or else I /= 65537
      then
         Fail ("13_10_2_uc_unpacked_bool_array: I=" & Integer'Image (I));
      end if;
   end Test_13_10_2_Uc_Bool_Arr;

   -- 7. [13_7_2_rtl_generic_subp_address] 'Address on UC / Unchecked_Deallocation
   procedure Test_13_7_2_Rtl_Gen_Addr is
      type Int_Ptr is access Integer;
      function F2I is new Unchecked_Conversion (Float, Integer);
      procedure Free_Int is new Unchecked_Deallocation (Integer, Int_Ptr);
      A1 : constant System.Address := F2I'Address;
      A2 : constant System.Address := Free_Int'Address;
      P  : Int_Ptr := new Integer'(99);
      Bits : Integer;
   begin
      Bits := F2I (1.0);
      Free_Int (P);
      if A1 = A2 or else P /= null or else Bits = 0 then
         Fail ("13_7_2_rtl_generic_subp_address: invalid address or call");
      end if;
   end Test_13_7_2_Rtl_Gen_Addr;

   -- 8. [13_9_pragma_interface_c_struct_ret] pragma Interface C small struct ret
   procedure Test_13_9_C_Struct_Ret is
      type Div_T is record
         Quot  : Integer;
         Rem_V : Integer;
      end record;
      function Div (Numer, Denom : Integer) return Div_T;
      pragma Interface (C, Div);
      R1, R2 : Div_T;
   begin
      R1 := Div (17, 5);
      R2 := Div (15, 5);
      if R1.Quot /= 3 or else R1.Rem_V /= 2
        or else R2.Quot /= 3 or else R2.Rem_V /= 0
      then
         Fail ("13_9_pragma_interface_c_struct_ret: unexpected Div_T");
      end if;
   end Test_13_9_C_Struct_Ret;

   -- 9. [13_9_pragma_interface_overloaded] pragma Interface C on overloaded subps
   procedure Test_13_9_Overloaded is
      function Strlen (S : String) return Long_Integer;
      function Strlen (S : System.Address) return Long_Integer;
      pragma Interface (C, Strlen);
      S1 : constant String := "Hello" & ASCII.NUL;
      L1, L2 : Long_Integer;
   begin
      L1 := Strlen (S1);
      L2 := Strlen (S1'Address);
      if L1 /= 5 or else L2 /= 5 then
         Fail ("13_9_pragma_interface_overloaded: L1=" &
               Long_Integer'Image (L1) & " L2=" & Long_Integer'Image (L2));
      end if;
   end Test_13_9_Overloaded;

   -- 10. [13_3_13_10_2_enum_rep_in_memory_and_composites] Enum rep overlay & UC
   procedure Test_13_3_Enum_Rep_Composites is
      type Color is (Red, Green, Blue);
      for Color use (Red => 10, Green => 20, Blue => 30);
      type Rec is record
         C : Color;
      end record;
      function R2Ch is new Unchecked_Conversion (Rec, Character);
      function Ch2R is new Unchecked_Conversion (Character, Rec);
      V  : Color := Green;
      B  : Character;
      for B use at V'Address;
      R1 : Rec := (C => Green);
      R2 : Rec := Ch2R (Character'Val (20));
   begin
      if Character'Pos (B) /= 20
        or else Character'Pos (R2Ch (R1)) /= 20
        or else R2.C /= Green
      then
         Fail ("13_3_13_10_2_enum_rep_in_memory_and_composites: mismatch");
      end if;
   end Test_13_3_Enum_Rep_Composites;

   -- 11. [14_1_2_seq_dir_io-B1] Discriminant-dependent array component I/O
   procedure Test_14_1_2_B1 is
      type Dyn_Rec (Len : Integer) is record
         Data : String (1 .. Len);
      end record;
      subtype Rec_10 is Dyn_Rec (10);
      package S_IO is new Sequential_IO (Rec_10);
      package D_IO is new Direct_IO (Rec_10);
      SF : S_IO.File_Type;
      DF : D_IO.File_Type;
      W  : Rec_10 := (Len => 10, Data => "ABCDEFGHIJ");
      R  : Rec_10 := (Len => 10, Data => "..........");
   begin
      S_IO.Create (SF, S_IO.Out_File, "/tmp/adv39_b1_seq.dat");
      S_IO.Write (SF, W);
      W.Data := "ZZZZZZZZZZ";
      S_IO.Reset (SF, S_IO.In_File);
      S_IO.Read (SF, R);
      S_IO.Delete (SF);
      if R.Data /= "ABCDEFGHIJ" then
         Fail ("14_1_2_seq_dir_io-B1: SEQ=" & R.Data);
      end if;

      W.Data := "0123456789";
      R.Data := "..........";
      D_IO.Create (DF, D_IO.Inout_File, "/tmp/adv39_b1_dir.dat");
      D_IO.Write (DF, W, 1);
      W.Data := "YYYYYYYYYY";
      D_IO.Read (DF, R, 1);
      D_IO.Delete (DF);
      if R.Data /= "0123456789" then
         Fail ("14_1_2_seq_dir_io-B1: DIR=" & R.Data);
      end if;
   end Test_14_1_2_B1;

   -- 12. [14_1_2_seq_dir_io-B2] Direct_IO on unconstrained String raises Use_Error
   procedure Test_14_1_2_B2 is
      package S_Dir is new Direct_IO (String);
      F      : S_Dir.File_Type;
      Got_UE : Boolean := False;
   begin
      begin
         S_Dir.Create (F, S_Dir.Inout_File, "/tmp/adv39_b2.dat");
         S_Dir.Delete (F);
      exception
         when S_Dir.Use_Error =>
            Got_UE := True;
      end;
      if not Got_UE then
         Fail ("14_1_2_seq_dir_io-B2: expected Use_Error on unconstrained Direct_IO");
      end if;
   end Test_14_1_2_B2;

   -- 13. [14_1_2_seq_dir_io-B3] Null array String(1..0) I/O must not clobber memory
   procedure Test_14_1_2_B3 is
      subtype Null_Str is String (1 .. 0);
      package NS_Seq is new Sequential_IO (Null_Str);
      package NS_Dir is new Direct_IO (Null_Str);
      SF  : NS_Seq.File_Type;
      DF  : NS_Dir.File_Type;
      Big : String (1 .. 5) := "HELLO";
   begin
      NS_Seq.Create (SF, NS_Seq.Out_File, "/tmp/adv39_b3_seq.dat");
      NS_Seq.Write (SF, Big (2 .. 1));
      NS_Seq.Reset (SF, NS_Seq.In_File);
      Big (2) := 'X';
      NS_Seq.Read (SF, Big (2 .. 1));
      NS_Seq.Delete (SF);
      if Big /= "HXLLO" then
         Fail ("14_1_2_seq_dir_io-B3: SEQ=" & Big);
      end if;

      Big := "HELLO";
      NS_Dir.Create (DF, NS_Dir.Inout_File, "/tmp/adv39_b3_dir.dat");
      NS_Dir.Write (DF, Big (2 .. 1), 1);
      Big (2) := 'X';
      NS_Dir.Read (DF, Big (2 .. 1), 1);
      NS_Dir.Delete (DF);
      if Big /= "HXLLO" then
         Fail ("14_1_2_seq_dir_io-B3: DIR=" & Big);
      end if;
   end Test_14_1_2_B3;

   -- 14. [14_1_2_seq_dir_io-B4] Dynamic 0-length array Seq_IO raises End_Error
   procedure Test_14_1_2_B4 is
      procedure Run (N : Integer) is
         subtype Dyn_Str is String (1 .. N);
         package DS_IO is new Sequential_IO (Dyn_Str);
         F       : DS_IO.File_Type;
         X       : Dyn_Str;
         Got_EOF : Boolean := False;
         Got_EE  : Boolean := False;
      begin
         DS_IO.Create (F, DS_IO.Out_File, "/tmp/adv39_b4.dat");
         DS_IO.Reset (F, DS_IO.In_File);
         Got_EOF := DS_IO.End_Of_File (F);
         begin
            DS_IO.Read (F, X);
         exception
            when DS_IO.End_Error =>
               Got_EE := True;
         end;
         DS_IO.Delete (F);
         if not Got_EOF or else not Got_EE then
            Fail ("14_1_2_seq_dir_io-B4: EOF=" & Boolean'Image (Got_EOF) &
                  " End_Error=" & Boolean'Image (Got_EE));
         end if;
      end Run;
   begin
      Run (0);
   end Test_14_1_2_B4;

   -- 15. [14_1_2_seq_dir_io-B5] Failed Seq_IO.Reset preserves pushback peek byte
   procedure Test_14_1_2_B5 is
      package Int_Seq is new Sequential_IO (Integer);
      F1, F2 : Int_Seq.File_Type;
      V1, V2 : Integer := 0;
      Got_UE : Boolean := False;
      Path   : constant String := "/tmp/adv39_b5.dat";
   begin
      Int_Seq.Create (F1, Int_Seq.Out_File, Path);
      Int_Seq.Write (F1, 11111111);
      Int_Seq.Write (F1, 22222222);
      Int_Seq.Close (F1);

      Int_Seq.Open (F1, Int_Seq.In_File, Path);
      Int_Seq.Open (F2, Int_Seq.In_File, Path);
      Int_Seq.Delete (F2); -- unlink path while F1 stays open

      if Int_Seq.End_Of_File (F1) then
         Fail ("14_1_2_seq_dir_io-B5: unexpected EOF");
      end if;
      begin
         Int_Seq.Reset (F1, Int_Seq.In_File);
      exception
         when Int_Seq.Use_Error =>
            Got_UE := True;
            Int_Seq.Read (F1, V1);
            Int_Seq.Read (F1, V2);
      end;
      Int_Seq.Close (F1);
      if not Got_UE or else V1 /= 11111111 or else V2 /= 22222222 then
         Fail ("14_1_2_seq_dir_io-B5: Got_UE=" & Boolean'Image (Got_UE) &
               " V1=" & Integer'Image (V1) & " V2=" & Integer'Image (V2));
      end if;
   end Test_14_1_2_B5;

   -- 16. [14_3_8_append_exp_stack_overflow] Float_IO.Put with Exp => 100
   procedure Test_14_3_8_Exp_Overflow is
      package LF_IO is new Float_IO (Long_Float);
      Buf : String (1 .. 120) := (others => '*');
      Ok  : Boolean := True;
   begin
      LF_IO.Put (Buf, 1.5, Aft => 1, Exp => 100);
      -- 1.5E+ plus 99 zeros = 104 chars, right-justified in 120 => 16 leading spaces
      for I in 1 .. 16 loop
         if Buf (I) /= ' ' then
            Ok := False;
         end if;
      end loop;
      if Buf (17 .. 21) /= "1.5E+" then
         Ok := False;
      end if;
      for I in 22 .. 120 loop
         if Buf (I) /= '0' then
            Ok := False;
         end if;
      end loop;
      if not Ok then
         Fail ("14_3_8_append_exp_stack_overflow: Buf(1..25)='" &
               Buf (1 .. 25) & "'");
      end if;
   end Test_14_3_8_Exp_Overflow;

   -- 17. [14_3_6_empty_file_phantom_line] Empty text file has no phantom line
   procedure Test_14_3_6_Empty_File is
      package I_IO is new Integer_IO (Integer);
      F           : File_Type;
      S           : String (1 .. 10);
      L           : Natural;
      X           : Integer;
      Got_EOF     : Boolean := False;
      Got_GL_EE   : Boolean := False;
      Got_SL_EE   : Boolean := False;
      Got_W3_EE   : Boolean := False;
   begin
      Create (F, Out_File, "/tmp/adv39_empty.dat");
      Reset (F, In_File);
      Got_EOF := End_Of_File (F);

      begin
         Get_Line (F, S, L);
      exception
         when End_Error =>
            Got_GL_EE := True;
      end;

      Reset (F, In_File);
      begin
         Skip_Line (F);
      exception
         when End_Error =>
            Got_SL_EE := True;
      end;

      Reset (F, In_File);
      begin
         I_IO.Get (F, X, Width => 3);
      exception
         when End_Error =>
            Got_W3_EE := True;
         when Data_Error =>
            Got_W3_EE := False;
      end;

      Delete (F);
      if not Got_EOF or else not Got_GL_EE
        or else not Got_SL_EE or else not Got_W3_EE
      then
         Fail ("14_3_6_empty_file_phantom_line: EOF=" & Boolean'Image (Got_EOF) &
               " GL=" & Boolean'Image (Got_GL_EE) &
               " SL=" & Boolean'Image (Got_SL_EE) &
               " W3=" & Boolean'Image (Got_W3_EE));
      end if;
   end Test_14_3_6_Empty_File;

   -- 18. [14_3_8_fixed_io_f64_precision_loss] 64-bit Fixed_IO precision
   procedure Test_14_3_8_Fixed_Prec is
      type Hi_Fix is delta 0.0001 range -1.0E14 .. 1.0E14;
      for Hi_Fix'Small use 0.0001;
      package HF_IO is new Fixed_IO (Hi_Fix);
      H1  : constant Hi_Fix := 10_000_000_000_000.0001;
      H2  : Hi_Fix;
      Buf : String (1 .. 25);
      L   : Positive;
   begin
      HF_IO.Put (Buf, H1, Aft => 4, Exp => 0);
      if Buf /= "      10000000000000.0001" then
         Fail ("14_3_8_fixed_io_f64_precision_loss: Put='" & Buf & "'");
      end if;
      HF_IO.Get ("10000000000000.0001", H2, L);
      if H2 /= H1 or else L /= 19 then
         Fail ("14_3_8_fixed_io_f64_precision_loss: Get mismatch");
      end if;
   end Test_14_3_8_Fixed_Prec;

   -- 19. [14_3_8_based_real_scale_overflow] Based real literal Long_Float'Last
   procedure Test_14_3_8_Based_Real is
      package LF_IO is new Float_IO (Long_Float);
      V1, V2 : Long_Float;
      L1, L2 : Positive;
      Got_DE : Boolean := False;
   begin
      LF_IO.Get ("1.7976931348623157E+308", V1, L1);
      begin
         LF_IO.Get ("10#1.7976931348623157#E+308", V2, L2);
      exception
         when Data_Error =>
            Got_DE := True;
      end;
      if Got_DE or else V1 /= Long_Float'Last or else V2 /= Long_Float'Last then
         Fail ("14_3_8_based_real_scale_overflow: Got_DE=" &
               Boolean'Image (Got_DE));
      end if;
   end Test_14_3_8_Based_Real;

   -- 20. [Audit-B5] Direct_IO on unconstrained discriminant-dependent array record
   procedure Test_Direct_IO_Dyn_Rec is
      subtype Small_Len is Natural range 0 .. 50;
      type Var_Rec (Len : Small_Len := 0) is record
         Tag  : Integer := 99;
         Data : String (1 .. Len);
      end record;
      package Dir_Var is new Direct_IO (Var_Rec);

      type Unb_Rec (Len : Natural := 0) is record
         Data : String (1 .. Len);
      end record;
      package Dir_Unb is new Direct_IO (Unb_Rec);

      F      : Dir_Var.File_Type;
      FU     : Dir_Unb.File_Type;
      R5     : Var_Rec (5)  := (Len => 5, Tag => 202, Data => "World");
      R0     : Var_Rec (0)  := (Len => 0, Tag => 101, Data => "");
      R20    : Var_Rec (20) := (Len => 20, Tag => 303, Data => "12345678901234567890");
      Out_R  : Var_Rec;
      C10    : Var_Rec (10) := (Len => 10, Tag => 7, Data => "abcdefghij");
      Got_CE : Boolean := False;
      Got_UE : Boolean := False;
   begin
      Dir_Var.Create (F, Dir_Var.Inout_File, "");
      Dir_Var.Write (F, R5, To => 1);
      Dir_Var.Write (F, R0, To => 3);
      Dir_Var.Write (F, R20, To => 2);
      Dir_Var.Read (F, Out_R, From => 1);
      if Out_R.Len /= 5 or else Out_R.Tag /= 202 or else Out_R.Data /= "World" then
         Fail ("Audit-B5: slot 1 mismatch");
      end if;
      Dir_Var.Read (F, Out_R, From => 2);
      if Out_R.Len /= 20 or else Out_R.Tag /= 303
        or else Out_R.Data /= "12345678901234567890"
      then
         Fail ("Audit-B5: slot 2 mismatch");
      end if;
      Dir_Var.Read (F, Out_R, From => 3);
      if Out_R.Len /= 0 or else Out_R.Tag /= 101 or else Out_R.Data /= "" then
         Fail ("Audit-B5: slot 3 mismatch");
      end if;
      begin
         Dir_Var.Read (F, C10, From => 1);
      exception
         when Constraint_Error =>
            Got_CE := True;
      end;
      if not Got_CE or else C10.Data /= "abcdefghij" then
         Fail ("Audit-B5: constrained read did not raise CE or corrupted target");
      end if;
      Dir_Var.Close (F);

      begin
         Dir_Unb.Create (FU, Dir_Unb.Inout_File, "");
      exception
         when Dir_Unb.Use_Error =>
            Got_UE := True;
      end;
      if not Got_UE then
         Fail ("Audit-B5: unbounded dynamic record Direct_IO did not raise Use_Error");
      end if;
   end Test_Direct_IO_Dyn_Rec;

begin
   Test_13_1_5_02;
   Test_13_1_5_03;
   Test_13_1_5_05;
   Test_13_1_5_07;
   Test_13_1_5_08;
   Test_13_10_2_Uc_Bool_Arr;
   Test_13_7_2_Rtl_Gen_Addr;
   Test_13_9_C_Struct_Ret;
   Test_13_9_Overloaded;
   Test_13_3_Enum_Rep_Composites;
   Test_14_1_2_B1;
   Test_14_1_2_B2;
   Test_14_1_2_B3;
   Test_14_1_2_B4;
   Test_14_1_2_B5;
   Test_14_3_8_Exp_Overflow;
   Test_14_3_6_Empty_File;
   Test_14_3_8_Fixed_Prec;
   Test_14_3_8_Based_Real;
   Test_Direct_IO_Dyn_Rec;

   if Failed then
      raise Program_Error;
   else
      Put_Line ("ADV_39_OK");
   end if;
end Adv_39_Ch13_14_Rep_Io;
