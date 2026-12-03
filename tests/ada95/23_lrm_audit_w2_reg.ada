-- Wave 2 LRM Conformance Audit Regression Tests (ISO/IEC 8652:1995)
with Ada.Text_IO;               use Ada.Text_IO;
with Ada.Wide_Text_IO;
with Ada.Streams.Stream_IO;
with Ada.Tags;
with Ada.Task_Identification;
with Interfaces;                use Interfaces;
with Interfaces.C;
with Interfaces.C.Strings;
with System;
with Unchecked_Conversion;
with Unchecked_Deallocation;

procedure LRM_Audit_W2_Reg is
   procedure Check (Cond : Boolean; Label : String) is
   begin
      if Cond then
         Put_Line (Label & "=OK");
      else
         Put_Line (Label & "=FAIL");
      end if;
   end Check;

   -- 1. Decimal fixed-point truncation, S'Round, Duration reciprocal small
   type Dec2 is delta 0.01 digits 6;
   subtype Dec2_Pos is Dec2 range 0.00 .. 10.00;
   function Ident_F (X : Long_Float) return Long_Float is
   begin
      return X;
   end Ident_F;
   function F32_To_U32 is new Unchecked_Conversion (Float, Unsigned_32);

   -- 2. Modular 64-bit / Float -> Mod64 / S'Val / S'Mod
   type Mod64 is mod 2 ** 64;
   type Signed_Pos is range 0 .. 1000;
   for Signed_Pos'Size use 10;

   -- 3. Constrained & unconstrained array concatenation bounds (RM 4.5.3(6))
   subtype Idx_5_8 is Integer range 5 .. 8;
   type Arr_5_8 is array (Idx_5_8 range <>) of Integer;
   subtype Sub_Arr is Arr_5_8 (6 .. 7);
   type Con_5_8 is array (5 .. 8) of Integer;

   -- 4. 3/5/6/7-byte bitfield record rep + partial rep non-aliasing + Ptr.Field attrs
   type U24 is mod 2 ** 24;
   type U40 is mod 2 ** 40;
   type Packed_Odd is record
      A : U24;
      B : U40;
      C : Integer;
   end record;
   for Packed_Odd use record
      A at 0 range 0 .. 23;
      B at 3 range 0 .. 39;
      C at 8 range 0 .. 31;
   end record;
   type Packed_Odd_Ptr is access all Packed_Odd;

   type Partial_Rep is record
      Explicit_F : Integer;
      Auto_F     : Integer;
   end record;
   for Partial_Rep use record
      Explicit_F at 0 range 0 .. 31;
   end record;

   -- 5. Unchecked_Deallocation on unconstrained array
   type Int_Arr is array (Positive range <>) of Integer;
   type Int_Arr_Ptr is access Int_Arr;
   procedure Free_Int_Arr is new Unchecked_Deallocation (Int_Arr, Int_Arr_Ptr);

   -- 6. Custom char enum static ordering (RM 4.5.2(26))
   type Rev_Char is ('z', 'y', 'a');
   type Rev_Str is array (Positive range <>) of Rev_Char;

   -- 7. Tagged Child'Class'(Root_CW) qualification tag check (RM 4.7(4))
   package Tag_P is
      type Root is tagged record
         R : Integer := 1;
      end record;
      type Child is new Root with record
         C : Integer := 2;
      end record;
      type Sibling is new Root with record
         S : Integer := 3;
      end record;
   end Tag_P;

   -- 8. use type on generic function instantiation (primitive of Wrap declared in same package)
   generic
      type Item is private;
      with function Combine (L, R : Item) return Item;
   function Gen_Plus_Op (L, R : Item) return Item;
   function Gen_Plus_Op (L, R : Item) return Item is
   begin
      return Combine (L, R);
   end Gen_Plus_Op;

   package Gen_Op_P is
      type Wrap is record
         V : Integer;
      end record;
      function Add_Wrap (L, R : Wrap) return Wrap;
      function "+" is new Gen_Plus_Op (Wrap, Add_Wrap);
   end Gen_Op_P;

   package body Gen_Op_P is
      function Add_Wrap (L, R : Wrap) return Wrap is
      begin
         return (V => L.V + R.V + 10);
      end Add_Wrap;
   end Gen_Op_P;

   -- 9. Synchronous ATC entry fast-path with requeue with abort (no double execution!)
   protected Atc_PO is
      entry First (Count : in out Integer);
      entry Second (Count : in out Integer);
      procedure Open_Second;
   private
      S_Open : Boolean := False;
   end Atc_PO;

   protected body Atc_PO is
      entry First (Count : in out Integer) when True is
      begin
         Count := Count + 1;
         requeue Second with abort;
      end First;
      entry Second (Count : in out Integer) when S_Open is
      begin
         Count := Count + 10;
      end Second;
      procedure Open_Second is
      begin
         S_Open := True;
      end Open_Second;
   end Atc_PO;

   package LF_IO is new Ada.Text_IO.Float_IO (Long_Float);

begin
   -- Test 1: Decimal truncation, S'Round, Duration exact conversion
   declare
      D1 : constant Dec2 := Dec2 (Ident_F (1.239));
      D2 : constant Dec2 := Dec2 (Ident_F (-1.239));
      R1 : constant Dec2 := Dec2'Round (Ident_F (1.235));
      R2 : constant Dec2 := Dec2'Round (Ident_F (-1.235));
      R3 : constant Dec2 := Dec2_Pos'Round (Ident_F (1.245));
      Du1 : constant Duration := Duration (Ident_F (2.0));
      Du2 : constant Duration := Duration (Ident_F (-2.0));
   begin
      Check (D1 = 1.23 and then D2 = -1.23, "DEC_TRUNC");
      Check (R1 = 1.24 and then R2 = -1.24 and then R3 = 1.25, "DEC_ROUND");
      Check (Du1 = 2.0 and then Du2 = -2.0, "DUR_EXACT");
   end;

   -- Test 2: Float -> Mod64 (> 2^63), Fpow_F64(Integer'First), signed **, S'Val/S'Mod
   declare
      Big_F : constant Long_Float := Ident_F (1.0E+19);
      M64   : constant Mod64 := Mod64 (Big_F);
      SP    : Signed_Pos := 3;
      P_Min : constant Long_Float := Ident_F (2.0) ** Integer'First;
      M_Max : constant Mod64 := Mod64'Mod (-1);
   begin
      Check (M64 > Mod64 (2 ** 63), "FLT_TO_MOD64");
      Check (P_Min = 0.0, "FPOW_INT_FIRST");
      Check (SP ** 4 = 81, "SIGNED_PACKED_POW");
      Check (M_Max = Mod64'Last, "MOD64_NEG1");
   end;

   -- Test 3: Annex A.5.3 float attrs
   declare
      Zero_P : constant Long_Float := Ident_F (0.0);
      Zero_N : constant Long_Float := Long_Float'Copy_Sign (0.0, -1.0);
      Adj_PN : constant Long_Float := Long_Float'Adjacent (Zero_P, Zero_N);
      Adj_N1 : constant Long_Float := Long_Float'Adjacent (Zero_P, -1.0);
      Subn   : constant Long_Float := Long_Float'Scaling (Ident_F (1.5), -1025);
      LP     : constant Long_Float := Long_Float'Leading_Part (Subn, 1);
      Sc_Hi  : constant Long_Float := Long_Float'Scaling (Ident_F (1.0), -10000);
   begin
      -- RM A.5.3(50): Towards = X (+0.0 = -0.0) returns X (+0.0); Towards = -1.0 returns -subnormal_min
      Check (Adj_PN = 0.0 and then Long_Float'Copy_Sign (1.0, Adj_PN) > 0.0
             and then Adj_N1 < 0.0, "ADJ_ZERO");
      Check (LP > 0.0 and then LP <= Subn, "LEADING_PART_SUBN");
      Check (Sc_Hi = 0.0 and then Long_Float'Exponent (Zero_P) = 0, "SCALING_EXP");
   end;

   -- Test 4: Character'Width = 12 (RM 3.5(39))
   Check (Character'Width = 12, "CHAR_WIDTH");

   -- Test 5: Unconstrained vs constrained array concatenation bounds (RM 4.5.3(6))
   declare
      A : constant Sub_Arr := (6 => 10, 7 => 20);
      B : constant Arr_5_8 := A & 30;
      C : constant Con_5_8 := (5 => 1, 6 => 2, 7 => 3, 8 => 4);
      D : constant Con_5_8 := C (6 .. 7) & C (7 .. 8);
   begin
      Check (B'First = 6 and then B'Last = 8 and then B (6) = 10 and then B (8) = 30
             and then D'First = 5 and then D'Last = 8 and then D (5) = 2 and then D (8) = 4,
             "CONCAT_FIRST");
   end;

   -- Test 6: 3/5-byte bitfield record rep + partial rep non-aliasing + Ptr.Field attrs
   declare
      Obj : aliased Packed_Odd := (A => 16#ABCDEF#, B => 16#12_3456_789A#, C => -42);
      P   : constant Packed_Odd_Ptr := Obj'Unchecked_Access;
      PR  : Partial_Rep := (Explicit_F => 111, Auto_F => 222);
   begin
      Check (Obj.A = 16#ABCDEF# and then Obj.B = 16#12_3456_789A# and then Obj.C = -42, "ODD_BITFIELD");
      Check (P.A'Position = 0 and then P.A'First_Bit = 0 and then P.A'Last_Bit = 23 and then P.A'Size = 24, "PTR_FIELD_ATTR");
      PR.Explicit_F := 333;
      Check (PR.Explicit_F = 333 and then PR.Auto_F = 222, "PARTIAL_REP_NO_ALIAS");
   end;

   -- Test 7: Ada.Tags.Expanded_Name(No_Tag) -> Tag_Error (RM 3.9(15))
   declare
      Got_TE : Boolean := False;
   begin
      begin
         declare
            S : constant String := Ada.Tags.Expanded_Name (Ada.Tags.No_Tag);
         begin
            if S'Length = 0 then null; end if;
         end;
      exception
         when Ada.Tags.Tag_Error => Got_TE := True;
      end;
      Check (Got_TE, "NO_TAG_ERR");
   end;

   -- Test 8: Ada.Task_Identification
   declare
      Me     : constant Ada.Task_Identification.Task_Id := Ada.Task_Identification.Current_Task;
      Img    : constant String := Ada.Task_Identification.Image (Me);
      Got_PE : Boolean := False;
      Dummy  : Boolean := False;
   begin
      Check (Ada.Task_Identification."/=" (Me, Ada.Task_Identification.Null_Task_Id)
             and then not Ada.Task_Identification.Is_Terminated (Me)
             and then Ada.Task_Identification.Is_Callable (Me)
             and then Img'Length > 0, "TASK_ID_CUR");
      begin
         Dummy := Ada.Task_Identification.Is_Terminated (Ada.Task_Identification.Null_Task_Id);
      exception
         when Program_Error => Got_PE := True;
      end;
      Check (Got_PE and then not Dummy, "TASK_ID_NULL_PE");
   end;

   -- Test 9: Stream_IO Append_File + Set_Index(1) write without O_APPEND clobber
   declare
      package SIO renames Ada.Streams.Stream_IO;
      F   : SIO.File_Type;
      V1  : Integer := 0;
      V2  : Integer := 0;
      FN  : constant String := "/tmp/ada95_w2_sio_test.dat";
   begin
      SIO.Create (F, SIO.Out_File, FN);
      Integer'Write (SIO.Stream (F), 111);
      Integer'Write (SIO.Stream (F), 222);
      SIO.Close (F);

      SIO.Open (F, SIO.Append_File, FN);
      SIO.Set_Index (F, 1);
      Integer'Write (SIO.Stream (F), 999);
      SIO.Close (F);

      SIO.Open (F, SIO.In_File, FN);
      Integer'Read (SIO.Stream (F), V1);
      Integer'Read (SIO.Stream (F), V2);
      SIO.Delete (F);
      Check (V1 = 999 and then V2 = 222, "SIO_APPEND_SEEK");
   end;

   -- Test 10: Float_IO large Fore + Val_F64 based real
   declare
      Buf   : String (1 .. 320);
      F_Hex : constant Long_Float := Long_Float'Value ("16#1.8#");
   begin
      LF_IO.Put (Buf, 1.5, Aft => 2, Exp => 0);
      Check (Buf (Buf'Last - 3 .. Buf'Last) = "1.50" and then F_Hex = 1.5, "FLOAT_IO_HEX");
   end;

   -- Test 11: Interfaces.C.Strings.Value(Ptr, Len) with non-NUL buffer
   declare
      use Interfaces.C;
      Arr : aliased char_array := ('A', 'B', 'C', 'D');
      Ptr : constant Interfaces.C.Strings.chars_ptr :=
        Interfaces.C.Strings.To_Chars_Ptr (Arr'Unchecked_Access);
      S   : constant String := Interfaces.C.Strings.Value (Ptr, 3);
   begin
      Check (S = "ABC", "CSTR_NLEN");
   end;

   -- Test 12: Unchecked_Deallocation on unconstrained array
   declare
      P : Int_Arr_Ptr := new Int_Arr'(10, 20, 30, 40);
      Sum : Integer := 0;
   begin
      for I in P'Range loop
         Sum := Sum + P (I);
      end loop;
      Free_Int_Arr (P);
      Check (Sum = 100 and then P = null, "FREE_UNCON_ARR");
   end;

   -- Test 13: Wide_Text_IO codepoint > 255
   declare
      F  : Ada.Wide_Text_IO.File_Type;
      WC : constant Wide_Character := Wide_Character'Val (16#03A9#); -- Greek Omega
      In_C : Wide_Character := ' ';
   begin
      Ada.Wide_Text_IO.Create (F, Ada.Wide_Text_IO.Out_File, "/tmp/ada95_w2_wio.txt");
      Ada.Wide_Text_IO.Put (F, WC);
      Ada.Wide_Text_IO.Close (F);
      Ada.Wide_Text_IO.Open (F, Ada.Wide_Text_IO.In_File, "/tmp/ada95_w2_wio.txt");
      Ada.Wide_Text_IO.Get (F, In_C);
      Ada.Wide_Text_IO.Delete (F);
      Check (In_C = WC, "WIDE_IO_UTF8");
   end;

   -- Test 14: Custom char enum static ordering (RM 4.5.2(26))
   declare
      S1 : constant Rev_Str := "z";
      S2 : constant Rev_Str := "a";
   begin
      Check (S1 < S2 and then Rev_Str'("zy") < Rev_Str'("za"), "CUSTOM_CHAR_ENUM_ORD");
   end;

   -- Test 15: Child'Class (Root_CW) tag check (RM 4.6(42), 4.7(4))
   declare
      use Tag_P;
      CW_Child : Root'Class := Child'(R => 1, C => 2);
      CW_Sib   : Root'Class := Sibling'(R => 1, S => 3);
      Ok_C     : Boolean := False;
      Bad_S    : Boolean := False;
   begin
      declare
         Q : constant Child'Class := Child'Class'(Child'Class (CW_Child));
      begin
         Ok_C := (Q.R = 1);
      end;
      begin
         declare
            Q2 : constant Child'Class := Child'Class (CW_Sib);
         begin
            if Q2.R = 0 then null; end if;
         end;
      exception
         when Constraint_Error => Bad_S := True;
      end;
      Check (Ok_C and then Bad_S, "CW_QUAL_TAG_CHK");
   end;

   -- Test 16: use type on generic function instantiation
   declare
      use type Gen_Op_P.Wrap;
      W : constant Gen_Op_P.Wrap := Gen_Op_P.Wrap'(V => 3) + Gen_Op_P.Wrap'(V => 4);
   begin
      Check (W.V = 17, "USE_TYPE_GEN_FN");
   end;

   -- Test 17: Synchronous ATC entry fast-path + requeue with abort (First runs ONCE!)
   declare
      Hits : Integer := 0;
      Abortable_Ran : Boolean := False;
   begin
      select
         Atc_PO.First (Hits);
      then abort
         Abortable_Ran := True;
         Atc_PO.Open_Second;
         delay 0.05;
      end select;
      Check (Hits = 11 and then Abortable_Ran, "ATC_SYNC_REQUEUE");
   end;

   -- Test 18: Unchecked_Conversion
   Check (F32_To_U32 (1.0) = 16#3F80_0000#, "UNCHECKED_CONV_F32");
end LRM_Audit_W2_Reg;
