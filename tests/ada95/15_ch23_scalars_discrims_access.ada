with Ada.Text_IO; use Ada.Text_IO;

procedure Test_15_Ch23_Scalars_Discrims_Access is
   -- 1. RM J.2 alternate based literals
   Alt_Int : constant Integer := 16:FF:;
   Alt_Flt : constant Float   := 16:0.8:E1;

   -- 2. Distinct Latin-1 identifiers
   À : Integer := 11;
   Á : Integer := 22;

   function F_É (X : Integer) return Integer is
   begin
      return X + 100;
   end F_É;

   function F_È (X : Integer) return Integer is
   begin
      return X + 200;
   end F_È;

   -- 3. Derived enumeration types
   type D_Bool is new Boolean;
   type Color is (Red, Green, Blue);
   type Sub_Color is new Color;

   -- 4. User-defined character enumeration type
   type My_Char is ('a', 'b', ''');

   -- 5. Scalar array-element & record-field assignments
   subtype Tiny_Int is Integer range 1 .. 10;
   type Byte_U8 is mod 256;
   type Byte_Arr is array (1 .. 4) of Byte_U8;
   type Tiny_Arr is array (1 .. 3) of Tiny_Int;
   type Flt_Arr is array (1 .. 3) of Float;
   type Pack_Rec is record
      B1 : Byte_U8;
      T  : Tiny_Int;
      B2 : Byte_U8;
      F  : Float;
   end record;

   -- 6. Constrained discriminated records
   type Mut (D : Integer := 1) is record
      V : Integer := 0;
   end record;
   subtype Con_Mut is Mut (7);

   procedure Check_Con (X : in out Mut; Tag : String) is
   begin
      Put_Line (Tag & "=" & Boolean'Image (X'Constrained));
   end Check_Con;

   -- 7. Variant record
   type Var_Rec (Flag : Boolean := False) is record
      Common : Integer := 10;
      case Flag is
         when False =>
            A : Integer := 111;
         when True =>
            B : Integer := 222;
      end case;
   end record;

   -- 8. Discriminant-dependent array component
   type Vec is array (Positive range <>) of Integer;
   type Buf (Len : Natural) is record
      Data : Vec (1 .. Len);
   end record;

   -- 9. Fixed-point and decimal fixed-point
   type Fix is delta 0.25 range -10.0 .. 10.0;
   type Money is delta 0.01 digits 9;
   type Prec3 is delta 0.001 digits 9;

   -- 10 & 11. Dynamic scalar subtype bounds & array index subtype compat
   procedure Test_Dynamic_Bounds (Lo, Hi : Integer) is
      subtype Dyn is Integer range Lo .. Hi;
      V : Dyn := Lo;
   begin
      Put_Line ("DYN_FIRST=" & Integer'Image (Dyn'First));
      Put_Line ("DYN_LAST=" & Integer'Image (Dyn'Last));

      begin
         V := Hi + 1;
         Put_Line ("DYN_ASSIGN_CE=FAIL" & Integer'Image (V));
      exception
         when Constraint_Error =>
            Put_Line ("DYN_ASSIGN_CE=OK");
      end;

      begin
         declare
            subtype Bad_Dyn is Dyn range Lo - 1 .. Hi;
            X : Bad_Dyn := Lo;
         begin
            Put_Line ("DYN_ELAB_CE=FAIL" & Integer'Image (X));
         end;
      exception
         when Constraint_Error =>
            Put_Line ("DYN_ELAB_CE=OK");
      end;

      begin
         declare
            type Arr_Base is array (Dyn range <>) of Integer;
            subtype Bad_Arr is Arr_Base (Lo - 1 .. Hi);
            A : Bad_Arr := (others => 0);
         begin
            Put_Line ("ARR_IDX_CE=FAIL" & Integer'Image (A'Length));
         end;
      exception
         when Constraint_Error =>
            Put_Line ("ARR_IDX_CE=OK");
      end;
   end Test_Dynamic_Bounds;

   -- 12. Multi-controlling-operand dispatching tag mismatch
   package Multi_Disp is
      type Root is tagged record
         X : Integer;
      end record;
      function Combine (A, B : Root) return Integer;

      type Child is new Root with record
         Y : Integer;
      end record;
      function Combine (A, B : Child) return Integer;
   end Multi_Disp;

   package body Multi_Disp is
      function Combine (A, B : Root) return Integer is
      begin
         return A.X + B.X;
      end Combine;

      function Combine (A, B : Child) return Integer is
      begin
         return A.X + B.X + A.Y + B.Y;
      end Combine;
   end Multi_Disp;

   -- 13 & 14. Modular **, signed ** overflow, U64'Image, 'Mod
   type Mod10 is mod 10;
   type U64 is mod 2**64;

   -- 15. Anonymous access parameters & dynamic accessibility check
   type Int_Ptr is access all Integer;
   Global_P : Int_Ptr := null;

   procedure Store (A : access Integer) is
   begin
      Global_P := Int_Ptr (A);
   end Store;

   Outer_V : aliased Integer := 42;
   Outer_P : Int_Ptr := Outer_V'Access;

   -- 16. Access-to-unconstrained-array
   type Int_Arr is array (Integer range <>) of Integer;
   type Arr_Ptr is access all Int_Arr;

   -- 17. Subtype accuracy attributes
   type F6 is digits 6;
   subtype F6_D4 is F6 digits 4;

   -- Locals
   DB1 : D_Bool := True;
   DB2 : D_Bool := False;
   SC  : Sub_Color := Green;
   MC  : My_Char := 'a';
   BA  : Byte_Arr := (10, 20, 30, 40);
   TA  : Tiny_Arr := (1, 5, 10);
   FA  : Flt_Arr  := (1.5, 2.5, 3.5);
   PR  : Pack_Rec := (B1 => 11, T => 5, B2 => 22, F => 4.25);

   C1  : Mut (5);
   C2  : Con_Mut;
   C3  : constant Mut := (D => 3, V => 30);
   U1  : Mut;

   VR  : Var_Rec (False);
   B4  : Buf (4);
   B0  : Buf (0);

   FX1 : Fix := 2.5;
   FX2 : Fix := 1.5;
   FXR : Fix;
   P_Pos : Prec3 := 1.239;
   P_Neg : Prec3 := -1.239;
   P_Half_Pos : Prec3 := 1.235;
   P_Half_Neg : Prec3 := -1.235;

   Neg_Exp : Integer := -1;
   Two_Int : Integer := 2;
   Big_Exp : Integer := 31;
   Dyn_Neg : Integer := -13;
   Dyn_Pos : Integer := 24;

   A1  : Arr_Ptr := new Int_Arr'(10 => 100, 11 => 200, 12 => 300);
   A2  : Arr_Ptr := new Int_Arr (5 .. 9);
   Sum : Integer := 0;
begin
   -- 1. Alternate based literals
   Put_Line ("ALT_INT=" & Integer'Image (Alt_Int));
   Put_Line ("ALT_FLT=" & Integer'Image (Integer (Alt_Flt)));

   -- 2. Distinct Latin-1 identifiers
   Put_Line ("LATIN1_VARS=" & Integer'Image (À) & "," & Integer'Image (Á));
   Put_Line ("LATIN1_FNS=" & Integer'Image (F_É (5)) & "," & Integer'Image (F_È (5)));

   -- 3. Derived enumerations
   Put_Line ("DBOOL=" & D_Bool'Image (DB1 and not DB2) & "," & Boolean'Image (DB2 < DB1));
   Put_Line ("SCOLOR=" & Sub_Color'Image (Sub_Color'Succ (SC)) & "," & Integer'Image (Sub_Color'Pos (Blue)));

   -- 4. User-defined character enum
   Put_Line ("MYCHAR_POS=" & Integer'Image (My_Char'Pos (MC)) & "," & Integer'Image (My_Char'Pos (''')));
   Put_Line ("MYCHAR_SUCC=" & My_Char'Image (My_Char'Succ (MC)) & "," & My_Char'Image (My_Char'Succ ('b')));
   Put_Line ("MYCHAR_IMG=" & My_Char'Image ('''));

   -- 5. Scalar array-element & record-field assignments
   BA (2) := 99;
   Put_Line ("BA=" & Byte_U8'Image (BA (1)) & "," & Byte_U8'Image (BA (2))
             & "," & Byte_U8'Image (BA (3)) & "," & Byte_U8'Image (BA (4)));
   FA (2) := 7.25;
   Put_Line ("FA=" & Integer'Image (Integer (FA (1) * 4.0)) & ","
             & Integer'Image (Integer (FA (2) * 4.0)) & ","
             & Integer'Image (Integer (FA (3) * 4.0)));
   PR.T := 9;
   Put_Line ("PR=" & Byte_U8'Image (PR.B1) & "," & Tiny_Int'Image (PR.T)
             & "," & Byte_U8'Image (PR.B2) & "," & Integer'Image (Integer (PR.F * 4.0)));
   begin
      declare
         Bad_Val : Integer := 99;
      begin
         TA (2) := Bad_Val;
         Put_Line ("TA_CE=FAIL");
      end;
   exception
      when Constraint_Error =>
         Put_Line ("TA_CE=OK");
   end;
   begin
      declare
         Bad_Val : Integer := 0;
      begin
         PR.T := Bad_Val;
         Put_Line ("PR_CE=FAIL");
      end;
   exception
      when Constraint_Error =>
         Put_Line ("PR_CE=OK");
   end;

   -- 6. Constrained discriminated records
   Put_Line ("DISC_INIT=" & Integer'Image (C1.D) & "," & Integer'Image (C2.D)
             & "," & Integer'Image (C3.D) & "," & Integer'Image (U1.D));
   Put_Line ("CON_C1=" & Boolean'Image (C1'Constrained));
   Put_Line ("CON_C2=" & Boolean'Image (C2'Constrained));
   Put_Line ("CON_C3=" & Boolean'Image (C3'Constrained));
   Put_Line ("CON_U1=" & Boolean'Image (U1'Constrained));
   Check_Con (C1, "PARAM_C1");
   Check_Con (U1, "PARAM_U1");
   U1 := (D => 9, V => 90);
   Put_Line ("U1_UPD=" & Integer'Image (U1.D) & "," & Integer'Image (U1.V));
   begin
      C1 := (D => 6, V => 1);
      Put_Line ("CON_ASSIGN_CE=FAIL");
   exception
      when Constraint_Error =>
         Put_Line ("CON_ASSIGN_CE=OK");
   end;

   -- 7. Variant record inactive component read & write
   Put_Line ("VR_ACTIVE=" & Integer'Image (VR.A));
   begin
      declare
         Dummy : Integer := VR.B;
      begin
         Put_Line ("VR_READ_CE=FAIL" & Integer'Image (Dummy));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("VR_READ_CE=OK");
   end;
   begin
      VR.B := 999;
      Put_Line ("VR_WRITE_CE=FAIL");
   exception
      when Constraint_Error =>
         Put_Line ("VR_WRITE_CE=OK");
   end;

   -- 8. Discriminant-dependent array component
   B4.Data := (10, 20, 30, 40);
   Put_Line ("BUF4=" & Integer'Image (B4.Data'Length) & ","
             & Integer'Image (B4.Data (1) + B4.Data (4)));
   Put_Line ("BUF0=" & Integer'Image (B0.Data'Length));

   -- 9. Fixed-point & decimal
   Put_Line ("FIX_BOUNDS=" & Boolean'Image (Fix'First = -10.0 and then Fix'Last = 10.0));
   FXR := Fix (FX1 * FX2);
   Put_Line ("FIX_MUL=" & Boolean'Image (FXR = 3.75));
   begin
      declare
         Big : Fix := 8.0;
         R   : Fix;
      begin
         R := Big + 5.0;
         Put_Line ("FIX_CE=FAIL" & Boolean'Image (R = 0.0));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("FIX_CE=OK");
   end;
   Put_Line ("DEC_TRUNC=" & Money'Image (Money (P_Pos)) & "," & Money'Image (Money (P_Neg)));
   Put_Line ("DEC_ROUND=" & Money'Image (Money'Round (P_Half_Pos)) & "," & Money'Image (Money'Round (P_Half_Neg)));

   -- 10 & 11. Dynamic bounds & array index subtype compatibility
   Test_Dynamic_Bounds (10, 20);

   -- 12. Multi-controlling-operand dispatching tag mismatch
   declare
      R_CW  : Multi_Disp.Root'Class := Multi_Disp.Root'(X => 3);
      C_CW1 : Multi_Disp.Root'Class := Multi_Disp.Child'(X => 3, Y => 10);
      C_CW2 : Multi_Disp.Root'Class := Multi_Disp.Child'(X => 4, Y => 20);
   begin
      Put_Line ("DISP_MATCH=" & Integer'Image (Multi_Disp.Combine (C_CW1, C_CW2)));
      begin
         declare
            Bad : Integer := Multi_Disp.Combine (R_CW, C_CW1);
         begin
            Put_Line ("DISP_MISMATCH_CE=FAIL" & Integer'Image (Bad));
         end;
      exception
         when Constraint_Error =>
            Put_Line ("DISP_MISMATCH_CE=OK");
      end;
   end;

   -- 13 & 14. Modular **, signed ** overflow, U64'Image, 'Mod
   Put_Line ("MOD_POW=" & Mod10'Image (Mod10 (8) ** 3) & ","
             & Mod10'Image (Mod10 (3) ** 40) & ","
             & Mod10'Image (Mod10 (2) ** 65));
   begin
      declare
         M : Mod10 := Mod10 (3) ** Neg_Exp;
      begin
         Put_Line ("MOD_NEG_EXP_CE=FAIL" & Mod10'Image (M));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("MOD_NEG_EXP_CE=OK");
   end;
   begin
      declare
         Ovf : Integer := Two_Int ** Big_Exp;
      begin
         Put_Line ("SIGNED_POW_CE=FAIL" & Integer'Image (Ovf));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("SIGNED_POW_CE=OK");
   end;
   Put_Line ("U64_LAST=" & U64'Image (U64'Last));
   Put_Line ("MOD_ATTR=" & Mod10'Image (Mod10'Mod (-3)) & ","
             & Mod10'Image (Mod10'Mod (Dyn_Neg)) & ","
             & Mod10'Image (Mod10'Mod (Dyn_Pos)));

   -- 15. Anonymous access parameters & dynamic accessibility check
   Store (Outer_V'Access);
   Put_Line ("ANON_ACC1=" & Integer'Image (Global_P.all));
   Outer_V := 55;
   Store (Outer_P);
   Put_Line ("ANON_ACC2=" & Integer'Image (Global_P.all));
   begin
      declare
         Local_V : aliased Integer := 77;
      begin
         Store (Local_V'Access);
         Put_Line ("ANON_ACCESSIBILITY_PE=FAIL");
      end;
   exception
      when Program_Error =>
         Put_Line ("ANON_ACCESSIBILITY_PE=OK");
   end;

   -- 16. Access-to-unconstrained-array
   for I in A1'Range loop
      Sum := Sum + A1 (I);
   end loop;
   Put_Line ("ACC_ARR=" & Integer'Image (A1'First) & "," & Integer'Image (A1'Last)
             & "," & Integer'Image (A2'Length) & "," & Integer'Image (Sum));

   -- 17. Subtype accuracy attributes
   Put_Line ("F6_DIGITS=" & Integer'Image (F6'Digits) & "," & Integer'Image (F6_D4'Digits));
end Test_15_Ch23_Scalars_Discrims_Access;
