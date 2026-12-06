with Text_IO; use Text_IO;
with System; use System;
with Unchecked_Conversion;
with Sequential_IO;
with Direct_IO;

procedure Audit_47_Pack_Marshal_IO is

   function Addr_To_I64 is new Unchecked_Conversion (System.Address, Long_Integer);

   -- =========================================================================
   -- 1. Bit-packed element & slice renamings across scopes & nested capture
   --    (A83-02-02, 02-03, 06-03, 06-04, 06-05, 11-05, 14-03)
   -- =========================================================================
   procedure Test_Pack_Renamings is
      type Bits is array (Positive range <>) of Boolean;
      pragma Pack (Bits);
      subtype Bits16 is Bits (1 .. 16);

      package P is
         A   : Bits (1 .. 16) := (True, False, True, False, True, False, True, False,
                                  False, False, False, False, False, False, False, False);
         Idx : Positive := 3;
         Lo  : Positive := 2;
         Hi  : Positive := 6;
         RE  : Boolean renames A (Idx);
         RS  : Bits renames A (Lo .. Hi);
         procedure Run;
      end P;

      BA : Bits (1 .. 16) := (others => False);
      I1 : Positive := 5;
      L1 : Positive := 4;
      H1 : Positive := 10;
      El : Boolean renames BA (I1);
      Sl : Bits renames BA (L1 .. H1);

      package body P is
         procedure Set_False (X : out Boolean) is
         begin
            X := False;
         end Set_False;

         procedure Run is
         begin
            Idx := 12;
            Lo  := 1;
            Hi  := 2;
            Put_Line ("PKG_RE=" & Boolean'Image (RE)
                      & " RS2=" & Boolean'Image (RS (2))
                      & " RS3=" & Boolean'Image (RS (3)));
            RS (2) := True;  -- sets A(2), must NOT touch A(1)
            Set_False (RE);  -- clears A(3), must NOT touch A(1) or A(12)
            Put_Line ("PKG_AFTER=" & Boolean'Image (A (1)) & " " & Boolean'Image (A (2))
                      & " " & Boolean'Image (A (3)) & " " & Boolean'Image (A (12)));
         end Run;
      end P;

      procedure Nested is
      begin
         I1 := 11;
         L1 := 1;
         H1 := 2;
         El := True;     -- sets BA(5)
         Sl (7) := True; -- sets BA(7), must NOT touch BA(4) or BA(2)
         Put_Line ("CAP_EL=" & Boolean'Image (El)
                   & " SL_F=" & Integer'Image (Sl'First)
                   & " SL7=" & Boolean'Image (Sl (7)));
      end Nested;
   begin
      P.Run;
      Nested;
      Put_Line ("CAP_BA=" & Boolean'Image (BA (2)) & " " & Boolean'Image (BA (5))
                & " " & Boolean'Image (BA (7)) & " " & Boolean'Image (BA (11)));
   end Test_Pack_Renamings;

   -- =========================================================================
   -- 2. Null string literal "" assigned to unconstrained formal (A83-02-10)
   -- =========================================================================
   procedure Test_Null_String_Check is
      type Enum is (A, B, C);
      type E_Str is array (Enum range <>) of Character;
      SE : E_Str (B .. A);

      procedure Assign_Null (S : in out E_Str) is
      begin
         S := "";
         Put_Line ("NULL_STR=BUG_NO_CE");
      exception
         when Constraint_Error =>
            Put_Line ("NULL_STR=OK_CE");
      end Assign_Null;
   begin
      Assign_Null (SE);
   end Test_Null_String_Check;

   -- =========================================================================
   -- 3. Bit-packed concat slice elem, B16, RBool rep conv/concat/assign
   --    (A83-03-01, 03-02, 03-03, 03-04, 03-05)
   -- =========================================================================
   procedure Test_Packed_Ops_And_Derived_Bool is
      type Bit_Vec is array (Positive range <>) of Boolean;
      pragma Pack (Bit_Vec);
      type Bits4 is array (1 .. 4) of Boolean;
      pragma Pack (Bits4);
      type Bits4_List is array (Positive range <>) of Bits4;
      BV : Bit_Vec (1 .. 8) := (False, True, False, True, True, False, True, False);
      B0 : Bits4 := (False, False, False, False);
      L1 : constant Bits4_List := B0 & Bits4 (BV (2 .. 5));
      L2 : constant Bits4_List := Bits4 (BV (2 .. 5)) & B0;

      type B16 is new Boolean;
      for B16'Size use 16;
      type B16_Unp is array (1 .. 4) of B16;
      type B16_Pck is array (1 .. 4) of B16;
      pragma Pack (B16_Pck);
      type B16_UPck is array (Positive range <>) of B16;
      pragma Pack (B16_UPck);
      BP : B16_Pck := (False, True, False, True);

      type RBool is new Boolean;
      for RBool use (False => 3, True => 4);
      type RB_Unp is array (1 .. 4) of RBool;
      type RB_Pck is array (1 .. 4) of RBool;
      pragma Pack (RB_Pck);
      type RB_UPck is array (Positive range <>) of RBool;
      pragma Pack (RB_UPck);

      RU   : RB_Unp := (False, True, True, False);
      RP   : RB_Pck := RB_Pck (RU);
      RU2  : RB_Unp := RB_Unp (RP);
      BU   : B16_Unp := (False, True, True, False);
      BP2  : B16_Pck := B16_Pck (BU);
      BU2  : B16_Unp := B16_Unp (BP2);

      RPU  : RB_UPck (1 .. 2) := (False, True);
      CR   : constant RB_UPck := RPU & RBool'(False);
      CL   : constant RB_UPck := RBool'(True) & RPU;
      RBA  : RB_Pck := (False, False, False, False);
      B16C : constant B16_UPck := B16_UPck'(1 => False, 2 => True) & B16'(True);

      procedure Flip_B16 (X : in out B16) is
      begin
         X := not X;
      end Flip_B16;
   begin
      Put_Line ("CAT_SLICE=" & Boolean'Image (L1 (2) = Bits4'(True, False, True, True)
                                                and L2 (1) = Bits4'(True, False, True, True)));
      BP (1) := True;
      Flip_B16 (BP (2));
      Put_Line ("B16_OPS=" & Boolean'Image (BP (1) = True and BP (2) = False and B16C (3) = True));
      Put_Line ("PACK_CONV=" & Boolean'Image (RU2 = RU and BU2 = BU));
      RBA (2) := True;
      Put_Line ("RBOOL_OPS=" & RBool'Image (CR (3)) & " " & RBool'Image (CL (1)) & " " & RBool'Image (RBA (2)));
   end Test_Packed_Ops_And_Derived_Bool;

   -- =========================================================================
   -- 4. Bit-packed 'Address/'Size and renaming 'Address (A83-04-03, 04-04)
   -- =========================================================================
   procedure Test_Attrs_And_Ren_Addr is
      type Pack_Bool is array (1 .. 16) of Boolean;
      pragma Pack (Pack_Bool);
      PB : Pack_Bool := (others => False);

      K_Const : constant Integer := 42;
      K_Ren   : Integer renames K_Const;
      In_Ok   : Boolean := False;

      package Const_Pkg is
         PK : constant Integer := 77;
         PR : Integer renames PK;
      end Const_Pkg;

      procedure Check_In (X : in Integer) is
         XR : Integer renames X;
      begin
         In_Ok := (XR'Address = X'Address);
      end Check_In;
   begin
      Check_In (99);
      Put_Line ("PB_ATTR="
                & Long_Integer'Image (Addr_To_I64 (PB (9)'Address) - Addr_To_I64 (PB'Address))
                & Long_Integer'Image (Addr_To_I64 (PB (9 .. 16)'Address) - Addr_To_I64 (PB'Address))
                & Integer'Image (PB (9)'Size));
      Put_Line ("REN_ADDR=" & Boolean'Image (K_Ren'Address = K_Const'Address
                                             and Const_Pkg.PR'Address = Const_Pkg.PK'Address
                                             and In_Ok));
   end Test_Attrs_And_Ren_Addr;

   -- =========================================================================
   -- 5. Shared trailing byte bitfield preservation & bitfield checks
   --    (A83-05-01, 05-02, 05-03, 14-07)
   -- =========================================================================
   procedure Test_Bitfields is
      type Bits4 is array (1 .. 4) of Boolean;
      pragma Pack (Bits4);
      type U4 is range 0 .. 15;
      type Rec_Tail is record
         A : Bits4;
         B : U4;
      end record;
      for Rec_Tail use record
         A at 0 range 0 .. 3;
         B at 0 range 4 .. 7;
      end record;
      RT : Rec_Tail := (A => (True, False, True, False), B => 13);

      type U5 is range 0 .. 31;
      Lo_V : U5 := 1;
      Hi_V : U5 := 5;

      type Int_Arr is array (Integer range <>) of Integer;
      type Arr_Ptr is access Int_Arr;
      type Disc_BF_Rec (D : Positive := 3) is record
         P : Arr_Ptr (1 .. D);
      end record;
      for Disc_BF_Rec use record
         D at 0 range 0 .. 31;
         P at 4 range 1 .. 64;
      end record;
      DR    : Disc_BF_Rec (3);
      Bad_P : Arr_Ptr := new Int_Arr (1 .. 5);
      Ok_P  : Arr_Ptr := new Int_Arr (1 .. 3);
      Got_P : Arr_Ptr;
      CE_A, OK_B, CE_D : Boolean := False;

      function Next_Hi return U5 is
      begin
         Hi_V := Hi_V + 5;
         return Hi_V;
      end Next_Hi;
   begin
      RT.A := (False, True, False, True);
      Put_Line ("TAIL_BF=" & U4'Image (RT.B) & " " & Boolean'Image (RT.A (2)));

      declare
         type BF_Rec is record
            A, B : U5 range Lo_V .. Next_Hi; -- A: 1..10, B: 1..15
         end record;
         for BF_Rec use record
            A at 0 range 1 .. 16;
            B at 2 range 1 .. 16;
         end record;
         R : BF_Rec := (A => 5, B => 12);
      begin
         begin
            R.A := 12;
         exception
            when Constraint_Error => CE_A := True;
         end;
         R.B := 14;
         OK_B := (R.B = 14);
      end;

      begin
         DR.P := Bad_P;
      exception
         when Constraint_Error => CE_D := True;
      end;
      DR.P  := Ok_P;
      Got_P := DR.P;
      Put_Line ("BF_CHECKS=" & Boolean'Image (CE_A and OK_B and CE_D and Got_P = Ok_P and Got_P'Last = 3));
   end Test_Bitfields;

   -- =========================================================================
   -- 6. Packed<->Unpacked IN OUT/OUT view conversions & derived subprograms
   --    (A83-06-01, 11-04, 14-04)
   -- =========================================================================
   procedure Test_Packed_View_Conv_And_Derived is
      type U_Arr is array (1 .. 8) of Boolean;
      type P_Arr is new U_Arr;
      pragma Pack (P_Arr);

      type U_Unc is array (Positive range <>) of Boolean;
      type P_Unc is array (Positive range <>) of Boolean;
      pragma Pack (P_Unc);

      UV : U_Arr := (others => False);
      PV : P_Arr := (others => False);
      PD : P_Arr := (others => False);
      PU : P_Unc (1 .. 6) := (True, False, True, False, True, False);
      UU : U_Unc (1 .. 6) := (False, True, False, True, False, True);

      procedure Set_Unp (A : in out U_Arr) is
      begin
         A (1) := True; A (3) := True; A (7) := True;
      end Set_Unp;

      procedure Make_Out (A : out U_Arr) is
      begin
         A := (False, True, False, True, False, False, False, False);
      end Make_Out;

      procedure Set_Packed (A : in out P_Arr) is
      begin
         A (2) := True; A (5) := True; A (8) := True;
      end Set_Packed;

      procedure Flip_Unp_Unc (A : in out U_Unc) is
      begin
         for I in A'Range loop
            A (I) := not A (I);
         end loop;
      end Flip_Unp_Unc;

      procedure Flip_Pack_Unc (A : in out P_Unc) is
      begin
         for I in A'Range loop
            A (I) := not A (I);
         end loop;
      end Flip_Pack_Unc;
   begin
      Set_Unp (U_Arr (PV));
      Set_Packed (P_Arr (UV));
      Make_Out (U_Arr (PD));
      Flip_Unp_Unc (U_Unc (PU (2 .. 5)));
      Flip_Pack_Unc (P_Unc (UU (2 .. 5)));
      Put_Line ("VC_CON=" & Boolean'Image (PV (1) and not PV (2) and PV (3) and PV (7)
                                           and UV (2) and UV (5) and UV (8)));
      Put_Line ("VC_OUT=" & Boolean'Image (not PD (1) and PD (2) and not PD (3) and PD (4)));
      Put_Line ("VC_SLICE=" & Boolean'Image (PU (1) and PU (2) and not PU (3)
                                             and PU (4) and not PU (5) and not PU (6)
                                             and not UU (1) and not UU (2) and UU (3)
                                             and not UU (4) and UU (5) and UU (6)));
   end Test_Packed_View_Conv_And_Derived;

   -- =========================================================================
   -- 7. SM_REP custom enum renamings & 'Address overlays (A83-06-06, 11-01, 11-02)
   -- =========================================================================
   procedure Test_Enum_Rep_Encoding is
      type E is (A, B, C, D, F);
      for E use (A => -100, B => -5, C => 0, D => 42, F => 300);
      type Short_Int is range -32768 .. 32767;
      for Short_Int'Size use 16;

      package Enum_Pkg is
         C_F : constant E := F;
         R_F : E renames C_F;
      end Enum_Pkg;

      C_D  : constant E := D;
      OV_C : Short_Int;
      for OV_C use at C_D'Address;
      OV_R : Short_Int;
      for OV_R use at Enum_Pkg.R_F'Address;

      procedure Check (X : E) is
         R    : E renames X;
         OV_P : Short_Int;
         for OV_P use at X'Address;
         procedure Inner is
         begin
            Put_Line ("CAP_ENUM=" & E'Image (R) & Integer'Image (E'Pos (R))
                      & Short_Int'Image (OV_P));
         end Inner;
      begin
         Inner;
      end Check;
   begin
      Put_Line ("ADDR_ENUM=" & Short_Int'Image (OV_C) & Short_Int'Image (OV_R));
      Check (F);
   end Test_Enum_Rep_Encoding;

   -- =========================================================================
   -- 8. Task entry bit-packed slice & rep-changed record view conv (A83-07-01, 07-02, 14-05)
   -- =========================================================================
   procedure Test_Entry_Marshalling is
      type UBool is array (Positive range <>) of Boolean;
      pragma Pack (UBool);
      subtype Bool4 is UBool (3 .. 6);

      A : UBool (1 .. 8) := (True, False, True, True, False, True, False, False);
      In_U, In_C : Boolean := False;

      type Base_R (D : Boolean := False) is record
         case D is
            when False => I : Integer := 0;
            when True  => F : Integer := 0;
         end case;
      end record;
      type Rep_R is new Base_R;
      for Rep_R use record
         D at 0 range 0 .. 7;
         I at 4 range 0 .. 31;
         F at 8 range 0 .. 31;
      end record;
      subtype Con_Rep_False is Rep_R (False);

      U : Base_R := (D => True, F => 99);
      Entry_IO_CE, Entry_Out_CE, Alive : Boolean := False;

      task T1 is
         entry EU (X : in out UBool);
         entry EC (X : in Bool4);
      end T1;

      task T2 is
         entry E_InOut (R : in out Rep_R);
         entry E_Out   (R : out Rep_R);
         entry Ping;
      end T2;

      task body T1 is
      begin
         accept EU (X : in out UBool) do
            In_U := (X (3) and X (4) and not X (5) and X (6));
            X (3) := False;
            X (5) := True;
         end EU;
         accept EC (X : in Bool4) do
            In_C := (not X (3) and X (4) and X (5) and X (6));
         end EC;
      end T1;

      task body T2 is
      begin
         loop
            select
               accept E_InOut (R : in out Rep_R) do null; end E_InOut;
            or
               accept E_Out (R : out Rep_R) do R := (D => False, I => 1); end E_Out;
            or
               accept Ping do Alive := True; end Ping;
               exit;
            end select;
         end loop;
      end T2;
   begin
      T1.EU (A (3 .. 6));
      T1.EC (A (3 .. 6));
      Put_Line ("ENT_SLICE=" & Boolean'Image (In_U and In_C
                                              and A (1) and not A (2) and not A (3)
                                              and A (4) and A (5) and A (6)));
      begin
         T2.E_InOut (Con_Rep_False (U));
      exception
         when Constraint_Error => Entry_IO_CE := True;
      end;
      begin
         T2.E_Out (Con_Rep_False (U));
      exception
         when Constraint_Error => Entry_Out_CE := True;
      end;
      begin
         T2.Ping;
      exception
         when Tasking_Error => Alive := False;
      end;
      Put_Line ("ENT_REC=" & Boolean'Image (Entry_IO_CE and Entry_Out_CE and Alive));
   end Test_Entry_Marshalling;

   -- =========================================================================
   -- 9. Generic formal IN OUT bound to packed slice & element (A83-10-01, 10-02)
   -- =========================================================================
   procedure Test_Generic_Packed_InOut is
      type P_Unc is array (Integer range <>) of Boolean;
      pragma Pack (P_Unc);
      PA  : P_Unc (1 .. 16) := (others => False);
      Lo  : Integer := 3;
      Hi  : Integer := 6;
      Idx : Integer := 9;

      generic
         S : in out P_Unc;
      package G_Slice is
         procedure Mark;
         function Count return Integer;
      end G_Slice;

      generic
         B : in out Boolean;
      package G_Elem is
         procedure Set_True;
         function Get return Boolean;
      end G_Elem;

      package body G_Slice is
         procedure Mark is
         begin
            S (S'First) := True;
            S (S'Last)  := True;
         end Mark;
         function Count return Integer is
            C : Integer := 0;
         begin
            for I in S'Range loop
               if S (I) then C := C + 1; end if;
            end loop;
            return C;
         end Count;
      end G_Slice;

      package body G_Elem is
         procedure Set_True is
         begin
            B := True;
         end Set_True;
         function Get return Boolean is
         begin
            return B;
         end Get;
      end G_Elem;

      package PS is new G_Slice (S => PA (Lo .. Hi));
      package PE is new G_Elem  (B => PA (Idx));
   begin
      Lo  := 1;
      Hi  := 2;
      Idx := 12;
      PS.Mark;
      PE.Set_True;
      Put_Line ("GEN_PACK=" & Integer'Image (PS.Count) & " "
                & Boolean'Image (PA (3) and PA (6) and not PA (1) and not PA (4)
                                 and PE.Get and PA (9) and not PA (12)));
   end Test_Generic_Packed_InOut;

   -- =========================================================================
   -- 10. Runtime & I/O fixes (A83-12-01, 12-02, 12-03, 13-01, 13-02, 14-08)
   -- =========================================================================
   procedure Test_Runtime_And_IO is
      -- A83-12-01: Text_IO.Set_Col on In_File
      F_T    : Text_IO.File_Type;
      S      : String (1 .. 10);
      L      : Natural;
      Ch     : Character := ' ';
      EOF_CE : Boolean := False;

      -- A83-12-02 / 13-01: Float_IO.Get 32-bit overflow -> Data_Error
      package Flt_IO is new Text_IO.Float_IO (Float);
      XF   : Float := 1.0;
      LF   : Positive := 1;
      Ovf1, Ovf2, Ovf3 : Boolean := False;

      -- A83-13-02: Ldexp_F64 subnormal single rounding
      package LF_IO is new Text_IO.Float_IO (Long_Float);
      function F64_To_I64 is new Unchecked_Conversion (Long_Float, Long_Integer);
      LX   : Long_Float := 0.0;
      LL   : Positive := 1;

      -- A83-12-03: Sequential_IO 1D bit-packed unconstrained length mismatch
      type Bit_Vec is array (Positive range <>) of Boolean;
      pragma Pack (Bit_Vec);
      package Bit_Seq is new Sequential_IO (Bit_Vec);
      BF     : Bit_Seq.File_Type;
      V5     : Bit_Vec (1 .. 5) := (True, False, True, False, True);
      V7     : Bit_Vec (1 .. 7) := (others => False);
      Seq_DE : Boolean := False;

      DIO_Path : constant String := "/tmp/ada83_audit47_dio.bin";
      TIO_Path : constant String := "/tmp/ada83_audit47_tio.txt";

      -- A83-14-08: Direct_IO.Size with dynamic constrained arrays in record
      function Runtime_4 return Integer is
         K : Integer := 2;
      begin
         return K * 2;
      end Runtime_4;
   begin
      -- 10a: Text_IO.Set_Col
      Create (F_T, Out_File, TIO_Path);
      New_Line (F_T);
      Put_Line (F_T, "AB");
      Put_Line (F_T, "12345");
      Close (F_T);
      Open (F_T, In_File, TIO_Path);
      Set_Col (F_T, 1); -- must skip empty line 1 to line 2
      Get_Line (F_T, S, L);
      -- Re-open to test Col=3 at EOL and Col=1 at EOF
      Reset (F_T, In_File);
      Skip_Line (F_T);
      Get (F_T, Ch); Get (F_T, Ch); -- now Col=3, End_Of_Line=True on "AB"
      Set_Col (F_T, 3);             -- must skip EOL and "12" to '3'
      Get (F_T, Ch);
      Skip_Line (F_T);
      begin
         Set_Col (F_T, 1); -- at EOF: must raise End_Error
      exception
         when Text_IO.End_Error => EOF_CE := True;
      end;
      Delete (F_T);
      Put_Line ("SETCOL=" & S (1 .. L) & " " & Ch & " " & Boolean'Image (EOF_CE));

      -- 10b: Float_IO.Get f32 overflow
      begin Flt_IO.Get ("3.5E+38", XF, LF);   exception when Text_IO.Data_Error => Ovf1 := True; end;
      begin Flt_IO.Get ("1.0E+100", XF, LF);  exception when Text_IO.Data_Error => Ovf2 := True; end;
      begin Flt_IO.Get ("-1.0E+50", XF, LF);  exception when Text_IO.Data_Error => Ovf3 := True; end;
      Put_Line ("FLT_OVF=" & Boolean'Image (Ovf1 and Ovf2 and Ovf3 and XF = 1.0));

      -- 10c: Subnormal single rounding in Ldexp_F64
      LF_IO.Get ("2#1.0000000000000000000000000000000000000000000000001011#E-1025", LX, LL);
      Put_Line ("LDEXP_OK=" & Boolean'Image (F64_To_I64 (LX) = 16#2000000000001#));

      -- 10d: Sequential_IO 1D bit-packed length mismatch
      Bit_Seq.Create (BF, Bit_Seq.Out_File, "");
      Bit_Seq.Write (BF, V5);
      Bit_Seq.Reset (BF, Bit_Seq.In_File);
      begin
         Bit_Seq.Read (BF, V7);
      exception
         when Bit_Seq.Data_Error => Seq_DE := True;
      end;
      Bit_Seq.Close (BF);
      Put_Line ("SEQ_PACK_DE=" & Boolean'Image (Seq_DE));

      -- 10e: Direct_IO.Size on reopened dynamic-array record file
      declare
         N : constant Integer := Runtime_4;
         subtype Dyn_Str is String (1 .. N);
         type DRec is record
            Tag : Integer;
            S1  : Dyn_Str;
            S2  : Dyn_Str;
         end record;
         package RIO is new Direct_IO (DRec);
         DF : RIO.File_Type;
         DR : DRec := (Tag => 0, S1 => "ABCD", S2 => "WXYZ");
         Sz : Integer := 0;
      begin
         RIO.Create (DF, RIO.Out_File, DIO_Path);
         for I in 1 .. 17 loop
            DR.Tag := I;
            RIO.Write (DF, DR, RIO.Positive_Count (I));
         end loop;
         RIO.Close (DF);
         RIO.Open (DF, RIO.In_File, DIO_Path);
         Sz := Integer (RIO.Size (DF));
         RIO.Delete (DF);
         Put_Line ("DIO_SIZE=" & Integer'Image (Sz));
      end;
   end Test_Runtime_And_IO;

begin
   Test_Pack_Renamings;
   Test_Null_String_Check;
   Test_Packed_Ops_And_Derived_Bool;
   Test_Attrs_And_Ren_Addr;
   Test_Bitfields;
   Test_Packed_View_Conv_And_Derived;
   Test_Enum_Rep_Encoding;
   Test_Entry_Marshalling;
   Test_Generic_Packed_InOut;
   Test_Runtime_And_IO;
end Audit_47_Pack_Marshal_IO;
