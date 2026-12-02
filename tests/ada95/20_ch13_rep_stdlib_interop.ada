with Ada.Text_IO;                       use Ada.Text_IO;
with Ada.Sequential_IO;
with Ada.Direct_IO;
with Ada.Streams;
with Ada.Unchecked_Deallocation;
with Ada.Strings;                       use Ada.Strings;
with Ada.Strings.Fixed;
with Ada.Strings.Unbounded;
with Ada.Strings.Bounded;
with Ada.Strings.Maps;
with Ada.Characters.Handling;
with Ada.Numerics;
with Ada.Numerics.Elementary_Functions;
with Ada.Numerics.Float_Random;
with Ada.Numerics.Discrete_Random;
with Ada.Real_Time;
with Ada.Command_Line;
with System;
with System.Storage_Elements;
with System.Address_To_Access_Conversions;
with Interfaces;
with Interfaces.C;
with Interfaces.C.Strings;

procedure Test_20_Ch13_Rep_Stdlib_Interop is
   -- 1. Address overlay
   type U8 is mod 256;
   type Byte4 is array (1 .. 4) of U8;

   -- 2. Enumeration representation clauses: positive, negative, >255
   type E_Pos is (A, B, C);
   for E_Pos use (A => 10, B => 20, C => 40);

   type E_Neg is (Neg_Lo, Zero_Mid, Pos_Hi);
   for E_Neg use (Neg_Lo => -5, Zero_Mid => 0, Pos_Hi => 5);

   type E_Wide is (W_Lo, W_Hi);
   for E_Wide use (W_Lo => 100, W_Hi => 500);

   type E_Pos_Arr is array (E_Pos) of Integer;
   type E_Neg_Arr is array (E_Neg) of Integer;
   type E_Wide_Arr is array (E_Wide) of Integer;

   -- 3. Record bitfields (non-negative signed range 0..3, cross-byte range 4..11)
   type Nibble_S is range 0 .. 3;
   type Wide8_U is mod 256;
   type Bit_Rec is record
      Lo  : Nibble_S;
      Mid : Wide8_U;
      Hi  : Nibble_S;
   end record;
   for Bit_Rec use record
      Lo  at 0 range 0 .. 3;
      Mid at 0 range 4 .. 11;
      Hi  at 1 range 4 .. 7;
   end record;
   for Bit_Rec'Size use 16;

   -- 4. pragma Pack on Boolean array and mod 256 array
   type Bool_Arr is array (1 .. 16) of Boolean;
   pragma Pack (Bool_Arr);
   type Mod_Arr is array (1 .. 8) of U8;
   pragma Pack (Mod_Arr);

   -- 7. System.Address_To_Access_Conversions (without 'use System;')
   package Int_Conv is new System.Address_To_Access_Conversions (Integer);

   -- 8. Unchecked_Deallocation with access all Integer
   type All_Int_Ptr is access all Integer;
   procedure Free_Int is new Ada.Unchecked_Deallocation (Integer, All_Int_Ptr);

   -- 10. Text_IO generic children
   package Color_IO is new Ada.Text_IO.Enumeration_IO (E_Pos);
   package U8_IO    is new Ada.Text_IO.Modular_IO (U8);
   package Flt_IO   is new Ada.Text_IO.Float_IO (Float);

   -- 11. Sequential_IO & Direct_IO
   package Seq_Int_IO is new Ada.Sequential_IO (Integer);
   package Dir_Int_IO is new Ada.Direct_IO (Integer);

   -- 12. Bounded strings
   package Bnd10 is new Ada.Strings.Bounded.Generic_Bounded_Length (10);

   -- 14. Discrete_Random
   subtype Die is Integer range 1 .. 6;
   package Die_Rand is new Ada.Numerics.Discrete_Random (Die);

   function Approx (V, Expected : Float; Tol : Float := 1.0E-4) return Boolean is
   begin
      return abs (V - Expected) < Tol;
   end Approx;

   -- Locals
   Overlay_X : Interfaces.Unsigned_32 := 16#0102_0304#;
   Overlay_B : Byte4;
   for Overlay_B'Address use Overlay_X'Address;

   S10 : String (1 .. 10) := "0123456789";
   BA  : Bool_Arr := (others => False);
   MA  : Mod_Arr := (1, 2, 3, 4, 5, 6, 7, 8);
   BR  : Bit_Rec := (Lo => 2, Mid => 16#A5#, Hi => 3);
begin
   -- 1. Address overlay (endian-independent byte sum check: 1+2+3+4 = 10)
   Put_Line ("OVERLAY_SUM=" & Integer'Image (Integer (Overlay_B (1)) + Integer (Overlay_B (2))
             + Integer (Overlay_B (3)) + Integer (Overlay_B (4))));

   -- 2. Enumeration representation clauses
   declare
      PA  : E_Pos_Arr := (A => 1, B => 2, C => 3);
      NA  : E_Neg_Arr := (Neg_Lo => -10, Zero_Mid => 0, Pos_Hi => 10);
      WA  : E_Wide_Arr := (W_Lo => 1000, W_Hi => 2000);
      Sum_P : Integer := 0;
      Sum_N : Integer := 0;
      Sum_W : Integer := 0;
      Case_R : Integer := 0;
   begin
      for V in E_Pos loop
         Sum_P := Sum_P + PA (V);
      end loop;
      for V in E_Neg loop
         Sum_N := Sum_N + NA (V);
      end loop;
      for V in E_Wide loop
         Sum_W := Sum_W + WA (V);
      end loop;

      case E_Neg'Val (2) is
         when Neg_Lo   => Case_R := 1;
         when Zero_Mid => Case_R := 2;
         when Pos_Hi   => Case_R := 3;
      end case;

      Put_Line ("ENUM_POS=" & Integer'Image (E_Pos'Pos (C)) & ","
                & E_Pos'Image (E_Pos'Val (1)) & ","
                & E_Pos'Image (E_Pos'Succ (A)) & ","
                & E_Pos'Image (E_Pos'Pred (C)) & ","
                & E_Pos'Image (E_Pos'Value ("B")) & ","
                & Integer'Image (Sum_P));
      Put_Line ("ENUM_NEG=" & Integer'Image (E_Neg'Pos (Neg_Lo)) & ","
                & E_Neg'Image (E_Neg'Succ (Neg_Lo)) & ","
                & E_Neg'Image (E_Neg'Pred (Pos_Hi)) & ","
                & Integer'Image (Sum_N) & "," & Integer'Image (Case_R));
      Put_Line ("ENUM_WIDE=" & Integer'Image (E_Wide'Pos (W_Hi)) & ","
                & E_Wide'Image (E_Wide'Val (0)) & ","
                & E_Wide'Image (E_Wide'Succ (W_Lo)) & ","
                & Integer'Image (Sum_W));
   end;

   -- 3. Record bitfields
   Put_Line ("BITFIELD1=" & Nibble_S'Image (BR.Lo) & ","
             & Wide8_U'Image (BR.Mid) & "," & Nibble_S'Image (BR.Hi));
   BR.Mid := 16#5A#;
   BR.Lo := 1;
   Put_Line ("BITFIELD2=" & Nibble_S'Image (BR.Lo) & ","
             & Wide8_U'Image (BR.Mid) & "," & Nibble_S'Image (BR.Hi));

   -- 4. pragma Pack on Boolean array and mod 256 array
   BA (1) := True;
   BA (7) := True;
   BA (16) := True;
   MA (4) := 200;
   Put_Line ("PACK_BOOL=" & Boolean'Image (BA (1)) & "," & Boolean'Image (BA (2)) & ","
             & Boolean'Image (BA (7)) & "," & Boolean'Image (BA (8)) & ","
             & Boolean'Image (BA (16)));
   Put_Line ("PACK_MOD=" & U8'Image (MA (3)) & "," & U8'Image (MA (4)) & "," & U8'Image (MA (5)));

   -- 5. 'Size, 'Alignment, 'Component_Size
   Put_Line ("REP_ATTRS=" & Integer'Image (S10'Size) & ","
             & Integer'Image (S10'Alignment) & ","
             & Integer'Image (String'Component_Size) & ","
             & Integer'Image (Mod_Arr'Component_Size));

   -- 6. Ada.Streams basic types (note: user Root_Stream_Type subclass requires library-level pkg per RM 3.9.1(3))
   declare
      Buf : Ada.Streams.Stream_Element_Array (1 .. 4) := (1, 2, 3, 4);
   begin
      Put_Line ("STREAM_ARR=" & Ada.Streams.Stream_Element_Offset'Image (Buf'Length) & ","
                & Ada.Streams.Stream_Element'Image (Buf (4)));
   end;

   -- 7. System.Storage_Elements, System."=", System.Address_To_Access_Conversions (no 'use System;')
   declare
      use System.Storage_Elements;
      Target : aliased Integer := 1234;
      A1     : System.Address := Target'Address;
      A2     : System.Address := A1 + Storage_Offset (8);
      Diff   : Storage_Offset := A2 - A1;
      Int_A  : Integer_Address := To_Integer (A1);
      A3     : System.Address := To_Address (Int_A);
      Aligned : Storage_Offset := A1 mod 1;
      P      : Int_Conv.Object_Pointer := Int_Conv.To_Pointer (A3);
   begin
      Put_Line ("SYS_ADDR=" & Boolean'Image (System."=" (A1, A3)) & ","
                & Boolean'Image (not System."=" (A1, A2)) & ","
                & Storage_Offset'Image (Diff) & ","
                & Storage_Offset'Image (Aligned) & ","
                & Integer'Image (P.all));
   end;

   -- 8. Unchecked_Deallocation with access all Integer
   declare
      P : All_Int_Ptr := new Integer'(555);
      V : Integer := P.all;
   begin
      Free_Int (P);
      Put_Line ("FREE_ALL=" & Integer'Image (V) & "," & Boolean'Image (P = null));
   end;

   -- 9. Interfaces, Interfaces.C, Interfaces.C.Strings
   declare
      use Interfaces;
      use Interfaces.C;
      use Interfaces.C.Strings;
      U16 : constant Unsigned_16 := 16#8001#;
      C_Buf : char_array := To_C ("Ada95", Append_Nul => True);
      No_Nul : char_array := To_C ("Hi", Append_Nul => False);
      Term_Err : Boolean := False;
      CS  : chars_ptr := New_String ("HelloC");
      Len : size_t := Strlen (CS);
      Val : String := Value (CS);
   begin
      Free (CS);
      begin
         declare
            Bad : String := To_Ada (No_Nul, Trim_Nul => True);
         begin
            Term_Err := Bad'Length < 0;
         end;
      exception
         when Terminator_Error =>
            Term_Err := True;
      end;

      Put_Line ("IFACE_ROT=" & Unsigned_16'Image (Shift_Right_Arithmetic (U16, 1)) & ","
                & Unsigned_16'Image (Rotate_Left (U16, 1)) & ","
                & Unsigned_16'Image (Rotate_Right (U16, 1)));
      Put_Line ("IFACE_C=" & To_Ada (C_Buf) & ","
                & Boolean'Image (Is_Nul_Terminated (C_Buf)) & ","
                & Boolean'Image (Is_Nul_Terminated (No_Nul)) & ","
                & Boolean'Image (Term_Err));
      Put_Line ("IFACE_CSTR=" & Val & "," & Integer'Image (Integer (Len)) & ","
                & Boolean'Image (CS = Null_Ptr));
   end;

   -- 10. Ada.Text_IO: Set_Col, Col, Line, Enumeration_IO, Modular_IO, Float_IO, string Put/Get, Reset/Mode/Name
   declare
      F       : File_Type;
      Col_V   : Positive_Count;
      Line_V  : Positive_Count;
      S_Enum  : String (1 .. 6) := (others => ' ');
      S_Mod   : String (1 .. 10) := (others => ' ');
      S_Flt   : String (1 .. 10) := (others => ' ');
      Got_E   : E_Pos;
      Got_U   : U8;
      Got_F   : Float;
      Last_I  : Positive;
      Read_Ln : String (1 .. 20);
      Read_N  : Natural;
      Has_Nm  : Boolean;
      M_Out   : Boolean;
      M_In    : Boolean;
   begin
      Create (F, Out_File, "/tmp/ada95_reg20_tio.txt");
      M_Out := Mode (F) = Out_File;
      Has_Nm := Ada.Strings.Fixed.Index (Name (F), "ada95_reg20_tio.txt") > 0;
      Set_Col (F, 5);
      Col_V := Col (F);
      Put_Line (F, "HI");
      Line_V := Line (F);
      Reset (F);
      Put_Line (F, "RESET_OK");
      Reset (F, In_File);
      M_In := Mode (F) = In_File;
      Get_Line (F, Read_Ln, Read_N);
      Delete (F);

      Color_IO.Put (To => S_Enum, Item => B);
      Color_IO.Get (From => S_Enum, Item => Got_E, Last => Last_I);
      U8_IO.Put (To => S_Mod, Item => 16#AB#, Base => 16);
      U8_IO.Get (From => S_Mod, Item => Got_U, Last => Last_I);
      Flt_IO.Put (To => S_Flt, Item => 3.25, Aft => 2, Exp => 0);
      Flt_IO.Get (From => S_Flt, Item => Got_F, Last => Last_I);

      Put_Line ("TIO_FILE=" & Boolean'Image (M_Out) & "," & Boolean'Image (M_In) & ","
                & Boolean'Image (Has_Nm) & ","
                & Positive_Count'Image (Col_V) & ","
                & Positive_Count'Image (Line_V) & ","
                & Read_Ln (1 .. Read_N));
      Put_Line ("TIO_STR=" & E_Pos'Image (Got_E) & "," & U8'Image (Got_U) & ","
                & Boolean'Image (Approx (Got_F, 3.25)));
   end;

   -- 11. Sequential_IO & Direct_IO: Is_Open, Reset, Mode
   declare
      SF : Seq_Int_IO.File_Type;
      DF : Dir_Int_IO.File_Type;
      SV : Integer := 0;
      DV : Integer := 0;
      S_Open1, S_Open2, D_Open1, D_Mode_OK : Boolean := False;
   begin
      Seq_Int_IO.Create (SF, Seq_Int_IO.Out_File, "/tmp/ada95_reg20_seq.bin");
      S_Open1 := Seq_Int_IO.Is_Open (SF);
      Seq_Int_IO.Write (SF, 4242);
      Seq_Int_IO.Reset (SF, Seq_Int_IO.In_File);
      Seq_Int_IO.Read (SF, SV);
      Seq_Int_IO.Delete (SF);
      S_Open2 := Seq_Int_IO.Is_Open (SF);

      Dir_Int_IO.Create (DF, Dir_Int_IO.Inout_File, "/tmp/ada95_reg20_dir.bin");
      D_Open1 := Dir_Int_IO.Is_Open (DF);
      D_Mode_OK := Dir_Int_IO."=" (Dir_Int_IO.Mode (DF), Dir_Int_IO.Inout_File);
      Dir_Int_IO.Write (DF, 9191, To => 2);
      Dir_Int_IO.Reset (DF);
      Dir_Int_IO.Read (DF, DV, From => 2);
      Dir_Int_IO.Delete (DF);

      Put_Line ("SEQ_DIR_IO=" & Boolean'Image (S_Open1) & "," & Boolean'Image (S_Open2) & ","
                & Integer'Image (SV) & "," & Boolean'Image (D_Open1) & ","
                & Boolean'Image (D_Mode_OK) & "," & Integer'Image (DV));
   end;

   -- 12. Strings.Fixed, Strings.Unbounded, Strings.Bounded, Strings.Maps
   declare
      use Ada.Strings.Fixed;
      use Ada.Strings.Unbounded;
      use Ada.Strings.Maps;
      Pat_Err  : Boolean := False;
      Drop_Err : Boolean := False;
      Idx_Err  : Boolean := False;
      Dst4     : String (1 .. 4);
      Dst5     : String (1 .. 5);
      U1       : Unbounded_String := To_Unbounded_String ("alpha");
      U2       : Unbounded_String := To_Unbounded_String ("beta");
      BS       : Bnd10.Bounded_String := Bnd10.To_Bounded_String ("abc");
      CS       : Character_Set := To_Set ("aeiou");
   begin
      begin
         declare
            Dummy : Natural := Index ("abc", "");
         begin
            Pat_Err := Dummy > 0;
         end;
      exception
         when Pattern_Error =>
            Pat_Err := True;
      end;

      begin
         Move ("ABCDEF", Dst4, Drop => Error);
      exception
         when Length_Error =>
            Drop_Err := True;
      end;
      Move ("ABCDEF", Dst4, Drop => Left);
      Move ("XY", Dst5, Justify => Right, Pad => '.');

      Replace_Element (U1, 1, 'A');
      begin
         declare
            Bad : String := Slice (U1, 2, 99);
         begin
            Idx_Err := Bad'Length < 0;
         end;
      exception
         when Index_Error =>
            Idx_Err := True;
      end;

      Bnd10.Append (BS, "XYZ");

      Put_Line ("STR_FIX=" & Natural'Image (Ada.Strings.Fixed.Index ("ababa", "ab", Going => Backward)) & ","
                & Boolean'Image (Pat_Err) & ","
                & Natural'Image (Ada.Strings.Fixed.Count ("ababa", "ab")) & ","
                & Boolean'Image (Drop_Err) & "," & Dst4 & "," & Dst5);
      Put_Line ("STR_UNB=" & Boolean'Image (U1 = To_Unbounded_String ("Alpha")) & ","
                & Boolean'Image (U1 < U2) & ","
                & Slice (U1, 2, 4) & "," & Boolean'Image (Idx_Err));
      Put_Line ("STR_BND_MAP=" & Bnd10.To_String (BS) & ","
                & Boolean'Image (Is_In ('e', CS)) & ","
                & Boolean'Image (Is_In ('z', CS)));
   end;

   -- 13. Ada.Characters.Handling (Latin-1 16#E9#, Is_ISO_646, To_Basic)
   declare
      use Ada.Characters.Handling;
      E_Acute : constant Character := Character'Val (16#E9#);
   begin
      Put_Line ("CHAR_HNDL=" & Boolean'Image (Is_Letter (E_Acute)) & ","
                & Boolean'Image (Is_Lower (E_Acute)) & ","
                & Boolean'Image (Is_ISO_646 (E_Acute)) & ","
                & Boolean'Image (Is_ISO_646 ('A')) & ","
                & To_Basic (E_Acute));
   end;

   -- 14. Elementary_Functions, Float_Random, Discrete_Random
   declare
      use Ada.Numerics;
      use Ada.Numerics.Elementary_Functions;
      Sqrt_Err, Log_Err, Asin_Err : Boolean := False;
      FG  : Ada.Numerics.Float_Random.Generator;
      F1, F2 : Float;
      DG  : Die_Rand.Generator;
      D1, D2 : Die;
   begin
      begin
         declare V : Float := Sqrt (-1.0); begin Sqrt_Err := V < 0.0; end;
      exception when Argument_Error => Sqrt_Err := True;
      end;
      begin
         declare V : Float := Log (-1.0); begin Log_Err := V < 0.0; end;
      exception when Argument_Error => Log_Err := True;
      end;
      begin
         declare V : Float := Arcsin (2.0); begin Asin_Err := V < 0.0; end;
      exception when Argument_Error => Asin_Err := True;
      end;

      Put_Line ("MATH_ERR=" & Boolean'Image (Sqrt_Err) & ","
                & Boolean'Image (Log_Err) & "," & Boolean'Image (Asin_Err));
      Put_Line ("MATH_FNS="
                & Boolean'Image (Approx (Cot (Pi / 4.0), 1.0)
                                 and then Approx (Arcsinh (0.0), 0.0)
                                 and then Approx (Arccosh (1.0), 0.0)
                                 and then Approx (Arctanh (0.0), 0.0)
                                 and then Approx (Sin (90.0, Cycle => 360.0), 1.0)
                                 and then Approx (Cos (180.0, Cycle => 360.0), -1.0)));

      Ada.Numerics.Float_Random.Reset (FG, 42);
      F1 := Ada.Numerics.Float_Random.Random (FG);
      Ada.Numerics.Float_Random.Reset (FG, 42);
      F2 := Ada.Numerics.Float_Random.Random (FG);

      Die_Rand.Reset (DG, 42);
      D1 := Die_Rand.Random (DG);
      Die_Rand.Reset (DG, 42);
      D2 := Die_Rand.Random (DG);

      Put_Line ("RANDOM=" & Boolean'Image (F1 in 0.0 .. 1.0 and then F1 = F2) & ","
                & Boolean'Image (D1 in Die and then D1 = D2));
   end;

   -- 15. Ada.Real_Time (To_Time_Span, Split, Time_Of) & Ada.Command_Line
   declare
      use Ada.Real_Time;
      TS  : Time_Span := To_Time_Span (0.5);
      T0  : Time := Time_Of (Seconds_Count (100), TS);
      SC  : Seconds_Count;
      TS2 : Time_Span;
   begin
      Split (T0, SC, TS2);
      Put_Line ("RT_SPLIT=" & Boolean'Image (SC = 100 and then TS2 = TS));
      Put_Line ("CMDLINE=" & Natural'Image (Ada.Command_Line.Argument_Count) & ","
                & Boolean'Image (Ada.Command_Line.Command_Name'Length > 0));
   end;
end Test_20_Ch13_Rep_Stdlib_Interop;
