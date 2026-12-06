with Text_IO; use Text_IO;
with Unchecked_Conversion;

procedure Audit_48_Types_Gen_Rep_Elab is

   procedure Assert (Cond : Boolean; Tag : String) is
   begin
      if not Cond then
         Put_Line ("FAIL " & Tag);
         raise Program_Error;
      end if;
   end Assert;

   -- =========================================================================
   -- 1. 64-bit Fixed-Point Exactness & Float +/-Inf (A83-01-01..05)
   -- =========================================================================
   procedure Test_Scalars_01 is
      -- A83-01-01: exact static fixed-point subtype compatibility beyond 53 bits
      D62 : constant := 2.0**(-62);
      D63 : constant := 2.0**(-63);
      type F62 is delta D62 range -1.0 .. 1.0;

      -- A83-01-02: Small = 2.0**(-63) exact scaling (>53-bit precision preserved)
      type F63 is delta D63 range -1.0 .. 1.0;
      type F62_W is delta D62 range -2.0 .. 2.0;

      -- A83-01-03: +2**63 literal overflow not silently clamped
      type F_Big is delta 1.0 range -10.0 .. 9_223_372_036_854_775_807.0;

      -- A83-01-04: 8-bit and 16-bit fixed-point storage & arithmetic
      type F8 is delta 0.125 range -16.0 .. 15.875;
      for F8'Size use 8;
      type F16 is delta 0.0625 range -2048.0 .. 2047.9375;
      for F16'Size use 16;

      Caught : Boolean;
      A63    : F63;
      B62    : F62_W;
      V8     : F8;
      V16    : F16;

      function Id_Int (X : Integer) return Integer is
      begin
         return X;
      end Id_Int;

      function Id_Flt (X : Float) return Float is
      begin
         return X;
      end Id_Flt;
   begin
      -- A83-01-01: near-boundary valid subtype succeeds; 1-ULP over upper bound fails
      declare
         subtype Ok_Sub is F62 range -1.0 .. 1.0 - D62;
         X : Ok_Sub := 1.0 - D62;
      begin
         Assert (X > 0.0, "A83-01-01-ok");
      end;

      Caught := False;
      begin
         declare
            subtype Bad_Sub is F62 range 0.0 .. 1.0 + D62;
            X : Bad_Sub := 0.0;
         begin
            Assert (X = 0.0, "A83-01-01-unreachable");
         end;
      exception
         when Constraint_Error => Caught := True;
      end;
      Assert (Caught, "A83-01-01-ce");

      -- A83-01-02: exact scaling for Small = 2.0**(-63) preserves low ticks beyond 53 bits
      A63 := 0.5 + 4 * F63'Small;
      B62 := F62_W (A63);
      Assert (B62 = 0.5 + 2 * F62_W'Small, "A83-01-02-exact-f63-to-f62");
      Assert (F63 (Id_Int (-1)) = -1.0 and then Integer (F63 (Id_Int (-1))) = -1, "A83-01-02-i2f-f2i");

      -- A83-01-03: static +2**63 literal must raise Constraint_Error instead of clamping
      Caught := False;
      begin
         declare
            X : F_Big := 9_223_372_036_854_775_808.0;
         begin
            Assert (X /= F_Big'Last, "A83-01-03-unreachable");
         end;
      exception
         when Constraint_Error => Caught := True;
      end;
      Assert (Caught, "A83-01-03-no-clamp");

      -- A83-01-04: 8-bit and 16-bit fixed-point 'Size, object 'Size, and integer-mixed ops
      V8 := 1.5;
      Assert (F8'Size = 8 and then V8'Size = 8, "A83-01-04-f8-size");
      Assert (F16'Size = 16 and then V16'Size = 16, "A83-01-04-f16-size");
      Assert (V8 + 1.25 = 2.75, "A83-01-04-f8-add");
      Assert (Id_Int (3) * V8 = 4.5, "A83-01-04-f8-imul");
      V16 := -100.25;
      Assert (V16 * Id_Int (10) = -1002.5, "A83-01-04-f16-mul");
      Assert (Id_Int (-2) * V16 = 200.5, "A83-01-04-f16-imul");

      -- A83-01-05: +/-Inf must fail dynamic subtype range check against unconstrained float
      declare
         Zero_F : constant Float := Id_Flt (0.0);
         Inf_F  : constant Float := Id_Flt (1.0) / Zero_F;
      begin
         Assert (not (Inf_F in Float), "A83-01-05-in-float");
         Caught := False;
         begin
            declare
               subtype Bad_Inf is Float range 0.0 .. Inf_F;
               Z : Bad_Inf := 0.0;
            begin
               Assert (Z = 0.0, "A83-01-05-unreachable-pos");
            end;
         exception
            when Constraint_Error => Caught := True;
         end;
         Assert (Caught, "A83-01-05-pos-inf");

         Caught := False;
         begin
            declare
               NInf_F : constant Float := -Inf_F;
               subtype Bad_NInf is Float range NInf_F .. 0.0;
               Z : Bad_NInf := 0.0;
            begin
               Assert (Z = 0.0, "A83-01-05-unreachable-neg");
            end;
         exception
            when Constraint_Error => Caught := True;
         end;
         Assert (Caught, "A83-01-05-neg-inf");
      end;

      Put_Line ("OK_01_SCALARS");
   end Test_Scalars_01;

   -- =========================================================================
   -- 2. Saved Constraints, Records & Discriminants
   --    (A83-02-01, 02-04/14-01, 02-05..08, 14-02, 14-06, 14-09)
   -- =========================================================================
   procedure Test_Records_Saved_02 is
      -- A83-02-01: recursive discriminated record must not poison Saved_Type_Ranges
      subtype Small is Natural range 0 .. 10;
      type Int_Arr is array (Positive range <>) of Integer;
      type Disc_Rec (N : Small := 3);
      type Disc_Rec_Ptr is access Disc_Rec;
      type Disc_Rec (N : Small := 3) is record
         Data : Int_Arr (1 .. N) := (others => 7);
         Next : Disc_Rec_Ptr;
      end record;
      DP1 : Disc_Rec (3);
      DP2 : Disc_Rec (5);

      -- A83-02-04 / A83-14-01: sliding in record component default init
      subtype S10 is String (11 .. 15);
      type Slide_Rec is record
         Txt : S10 := "HELLO";
      end record;
      SR : Slide_Rec;

      -- A83-02-06: array type component subtype dynamic bound evaluated once
      Eval_Cnt : Integer := 0;

      -- A83-02-07: > 8 discriminants saved on record subtype
      type Big_Disc (D1, D2, D3, D4, D5, D6, D7, D8, D9, D10 : Integer := 0) is record
         Tag : Integer := 1;
      end record;

      -- A83-02-08: multi-identifier record component declaration evaluates bounds separately
      Comp_Calls : Integer := 0;

      -- A83-14-02 & A83-14-06: generic subtype freezing & multi-id object bounds
      G_Calls : Integer := 0;
      function G_Next return Integer;

      generic
         Dummy : Integer;
      package G_Sub_Freeze is
         subtype S1 is Integer range 1 .. G_Next;
         A, B : String (1 .. G_Next);
         X, Y : Integer range 1 .. G_Next := 1;
         procedure Verify (Exp_Last : Integer; Exp_A, Exp_B : Integer; Exp_X_Max, Exp_Y_Max : Integer);
      end G_Sub_Freeze;

      Caught : Boolean;

      function Next_Hi return Integer is
      begin
         Eval_Cnt := Eval_Cnt + 1;
         return 5 + Eval_Cnt;
      end Next_Hi;

      function Comp_Side return Integer is
      begin
         Comp_Calls := Comp_Calls + 1;
         return Comp_Calls;
      end Comp_Side;

      function G_Next return Integer is
      begin
         G_Calls := G_Calls + 1;
         return G_Calls;
      end G_Next;

      function K_Ten (N : Integer) return Integer is
      begin
         return N * 10;
      end K_Ten;

      package body G_Sub_Freeze is
         procedure Verify (Exp_Last : Integer; Exp_A, Exp_B : Integer; Exp_X_Max, Exp_Y_Max : Integer) is
            C_X, C_Y : Boolean := False;
         begin
            Assert (S1'Last = Exp_Last, "A83-14-02-in-last");
            Assert (A'Last = Exp_A and then B'Last = Exp_B, "A83-14-06-ab-last");
            begin
               X := Exp_X_Max + 1;
            exception
               when Constraint_Error => C_X := True;
            end;
            Assert (C_X, "A83-14-06-x-ce");
            begin
               Y := Exp_Y_Max;
            exception
               when Constraint_Error => C_Y := True;
            end;
            Assert (not C_Y, "A83-14-06-y-ok");
         end Verify;
      end G_Sub_Freeze;
   begin
      -- A83-02-01
      Assert (DP1.N = 3 and then DP1.Data'Last = 3 and then DP2.N = 5 and then DP2.Data'Last = 5, "A83-02-01");

      -- A83-02-04 / A83-14-01
      Assert (SR.Txt'First = 11 and then SR.Txt'Last = 15 and then SR.Txt = "HELLO", "A83-02-04-slide");

      -- A83-02-05: anonymous constrained array object checks component subtype elaboration
      Caught := False;
      begin
         declare
            subtype Tiny_P is Positive range 1 .. 5;
            Lo : Integer := 0;
            Hi : Integer := 3;
            Bad_Arr : array (1 .. 2) of Tiny_P range Lo .. Hi;
         begin
            Assert (Bad_Arr'Length = 2, "A83-02-05-unreachable");
         end;
      exception
         when Constraint_Error => Caught := True;
      end;
      Assert (Caught, "A83-02-05-anon-arr");

      -- A83-02-06: component dynamic subtype evaluated once
      declare
         subtype Base_I is Integer range 1 .. 100;
         type Arr_Dyn_Comp is array (1 .. 3) of Base_I range 1 .. Next_Hi;
         V : Arr_Dyn_Comp := (1, 2, 3);
      begin
         Assert (Eval_Cnt = 1, "A83-02-06-once");
         Assert (V (3) = 3, "A83-02-06-val");
      end;

      -- A83-02-07: > 8 discriminants saved on record subtype
      declare
         subtype Big_Sub is Big_Disc (K_Ten (1), K_Ten (2), K_Ten (3), K_Ten (4), K_Ten (5),
                                      K_Ten (6), K_Ten (7), K_Ten (8), K_Ten (9), K_Ten (10));
         B : Big_Sub;
      begin
         Assert (B.D1 = 10 and then B.D8 = 80 and then B.D9 = 90 and then B.D10 = 100, "A83-02-07-10discs");
      end;

      -- A83-02-08: multi-id record component decl
      declare
         type R_Multi (D : Small := 5) is record
            A, B : Int_Arr (Comp_Side .. D);
         end record;
         RM : R_Multi;
      begin
         Assert (Comp_Calls = 2 and then RM.A'First = 1 and then RM.B'First = 2, "A83-02-08-multi");
      end;

      -- A83-14-02 & A83-14-06
      declare
         package I1 is new G_Sub_Freeze (1); -- S1:1, A:2, B:3, X:4, Y:5
         package I2 is new G_Sub_Freeze (2); -- S1:6, A:7, B:8, X:9, Y:10
      begin
         Assert (G_Calls = 10, "A83-14-02-calls");
         Assert (I1.S1'Last = 1 and then I2.S1'Last = 6, "A83-14-02-ext-last");
         I1.Verify (1, 2, 3, 4, 5);
         I2.Verify (6, 7, 8, 9, 10);
      end;

      -- A83-14-09: subtype alias of dynamically constrained record must not re-evaluate
      declare
         N_Calls : Integer := 0;
         function Next_N return Integer;
         type Rec (D : Integer := 1) is record
            V : Integer := 0;
         end record;
         function Next_N return Integer is
         begin
            N_Calls := N_Calls + 1;
            return N_Calls * 10;
         end Next_N;
      begin
         declare
            subtype S1 is Integer range 1 .. Next_N;
            subtype S2 is S1;
            subtype R1 is Rec (Next_N);
            subtype R2 is R1;
            X : R1;
            Y : R2;
         begin
            Assert (N_Calls = 2, "A83-14-09-calls");
            Assert (S1'Last = 10 and then S2'Last = 10, "A83-14-09-scalar");
            Assert (X.D = 20 and then Y.D = 20, "A83-14-09-rec");
         end;
      end;

      Put_Line ("OK_02_RECORDS_SAVED");
   end Test_Records_Saved_02;

   -- =========================================================================
   -- 3. Attributes, Rep Clauses & Unchecked_Conversion
   --    (A83-04-02, 04-05, 04-09, 11-03, 11-07, 11-08, 11-09)
   -- =========================================================================
   procedure Test_Attrs_Rep_UC_04_11 is
      -- A83-04-02: discrete minimal 'Size + explicit 'Size clause
      subtype Sub_Tiny is Integer range 0 .. 7;
      type Color is (Red, Green, Blue);
      type Exp_Sz is range 0 .. 7;
      for Exp_Sz'Size use 8;
      type R_Tiny is record
         F : Sub_Tiny;
      end record;
      for R_Tiny use record
         F at 0 range 0 .. 2;
      end record;
      RT : R_Tiny := (F => 5);

      generic
         type GD is (<>);
      function Gen_Disc_Size return Integer;

      -- A83-04-05: dynamic 'Last_Bit on discriminant-dependent array component
      type R_Dyn (N : Natural := 0) is record
         Arr  : String (1 .. N);
         Tail : Integer := 42;
      end record;
      V10 : R_Dyn (10);
      V0  : R_Dyn (0);

      -- A83-04-09: static empty unpacked array subtype 'Size = 0
      type Arr1 is array (Integer range <>) of Integer;
      subtype Null_Arr is Arr1 (1 .. 0);
      NA : Null_Arr;

      -- A83-11-03: same-size scalar UC to custom-SM_REP enum (sign/zero-ext bit width)
      type E8S is (EA, EB, EC);
      for E8S use (EA => -10, EB => -5, EC => 0);
      for E8S'Size use 8;
      type U8_S is range 0 .. 255;
      for U8_S'Size use 8;
      function U8_To_E8S is new Unchecked_Conversion (U8_S, E8S);

      type E8U is (EP, EQ);
      for E8U use (EP => 10, EQ => 200);
      for E8U'Size use 8;
      type S8_S is range -128 .. 127;
      for S8_S'Size use 8;
      function S8_To_E8U is new Unchecked_Conversion (S8_S, E8U);

      type EF32 is (ENeg_One, EDummy);
      for EF32 use (ENeg_One => -1082130432, EDummy => 0);
      for EF32'Size use 32;
      type Flt32 is digits 6;
      for Flt32'Size use 32;
      function Flt_To_EF32 is new Unchecked_Conversion (Flt32, EF32);

      -- A83-11-07: UC to single-component record with DN_RECORD_REP bitfield
      type Nib is range 0 .. 15;
      type BF_Rec is record
         Hi : Nib;
      end record;
      for BF_Rec use record
         Hi at 0 range 4 .. 7;
      end record;
      for BF_Rec'Size use 8;
      type U8 is range 0 .. 255;
      for U8'Size use 8;
      function U8_To_BF is new Unchecked_Conversion (U8, BF_Rec);
      BFV : BF_Rec;

      -- A83-11-08: constrained array with explicit 'Size clause
      type Two_B is array (1 .. 2) of Boolean;
      for Two_B'Size use 32;
      type I32 is range -2**31 .. 2**31 - 1;
      for I32'Size use 32;
      function Two_B_To_I32 is new Unchecked_Conversion (Two_B, I32);
      TB : Two_B := (True, False);

      -- A83-11-09: derived enum overriding wide parent SM_REP back to narrow codes
      type Wide_E is (W0, W1, W2);
      for Wide_E use (W0 => 0, W1 => 1000, W2 => 2000);
      type Narrow_E is new Wide_E;
      for Narrow_E use (W0 => 0, W1 => 1, W2 => 2);
      NE : Narrow_E := W2;

      function Gen_Disc_Size return Integer is
      begin
         return GD'Size;
      end Gen_Disc_Size;

      procedure Check_Formal_Null (A : Arr1) is
      begin
         Assert (A'Size >= Null_Arr'Size and then A'Size = 0, "A83-04-09-formal");
      end Check_Formal_Null;
   begin
      -- A83-04-02
      Assert (Sub_Tiny'Size = 3, "A83-04-02-sub-tiny");
      Assert (RT.F'Size >= Sub_Tiny'Size, "A83-04-02-obj-ge-type");
      Assert (Boolean'Size = 1, "A83-04-02-bool");
      Assert (Color'Size = 2, "A83-04-02-color");
      Assert (Positive'Size = 31, "A83-04-02-pos");
      Assert (Exp_Sz'Size = 8, "A83-04-02-explicit");
      declare
         function Tiny_Gen_Size is new Gen_Disc_Size (Sub_Tiny);
         function Bool_Gen_Size is new Gen_Disc_Size (Boolean);
      begin
         Assert (Tiny_Gen_Size = 3 and then Bool_Gen_Size = 1, "A83-04-02-generic");
      end;

      -- A83-04-05
      Assert (V10.Arr'Size = 80, "A83-04-05-sz10");
      Assert (V10.Arr'Last_Bit - V10.Arr'First_Bit + 1 = V10.Arr'Size, "A83-04-05-lb10");
      Assert (V0.Arr'Size = 0, "A83-04-05-sz0");
      Assert (V0.Arr'Last_Bit - V0.Arr'First_Bit + 1 = V0.Arr'Size, "A83-04-05-lb0");

      -- A83-04-09
      Assert (Null_Arr'Size = 0, "A83-04-09-type");
      Check_Formal_Null (NA);

      -- A83-11-03
      Assert (U8_To_E8S (251) = EB, "A83-11-03-u8-to-e8s");
      Assert (S8_To_E8U (-56) = EQ, "A83-11-03-s8-to-e8u");
      Assert (Flt_To_EF32 (-1.0) = ENeg_One, "A83-11-03-flt-to-ef32");

      -- A83-11-07
      BFV := U8_To_BF (16#A0#);
      Assert (BFV.Hi = 10, "A83-11-07-bf");

      -- A83-11-08
      Assert (Two_B'Size = 32, "A83-11-08-sz");
      Assert (Two_B_To_I32 (TB) /= 0, "A83-11-08-uc");

      -- A83-11-09
      Assert (Wide_E'Size = 11, "A83-11-09-wide-sz");
      Assert (Narrow_E'Size = 2, "A83-11-09-narrow-sz");
      Assert (Narrow_E'Pos (NE) = 2 and then Wide_E (NE) = W2, "A83-11-09-conv");

      Put_Line ("OK_04_11_ATTRS_REP_UC");
   end Test_Attrs_Rep_UC_04_11;

   -- =========================================================================
   -- 4. Generics Unification (A83-10-03, 10-04, 10-06, 10-07)
   -- =========================================================================
   procedure Test_Generics_10 is
      -- A83-10-03, A83-10-04, A83-10-06: 3+ outer generic instances + nested generic
      -- reading outer body var/const/renaming + formal private discriminant
      type Priv_Rec (D : Integer := 1) is record
         V : Integer := 0;
      end record;

      generic
         Init_V : Integer;
         type PT (D : Integer) is private;
      package Outer_G is
         function Read_D (X : PT) return Integer;
         generic
            Delta_V : Integer;
         function Inner_F (X : PT) return Integer;
      end Outer_G;

      R1 : Priv_Rec (5) := (D => 5, V => 0);

      package body Outer_G is
         State     : Integer := Init_V;
         State_Ren : Integer renames State;
         Bias      : constant Integer := Init_V * 10;

         function Read_D (X : PT) return Integer is
         begin
            return X.D;
         end Read_D;

         function Inner_F (X : PT) return Integer is
         begin
            State_Ren := State_Ren + Delta_V;
            return State_Ren + Bias + X.D;
         end Inner_F;
      end Outer_G;
   begin
      -- A83-10-03 / 10-04 / 10-06
      declare
         package O1 is new Outer_G (1, Priv_Rec);
         package O2 is new Outer_G (2, Priv_Rec);
         package O3 is new Outer_G (3, Priv_Rec);
         package O4 is new Outer_G (4, Priv_Rec);
         function F1 is new O1.Inner_F (100);
         function F2 is new O2.Inner_F (200);
         function F3 is new O3.Inner_F (300);
         function F4 is new O4.Inner_F (400);
      begin
         Assert (F1 (R1) = 1 + 100 + 10 + 5, "A83-10-03-o1");
         Assert (F2 (R1) = 2 + 200 + 20 + 5, "A83-10-03-o2");
         Assert (F3 (R1) = 3 + 300 + 30 + 5, "A83-10-03-o3");
         Assert (F4 (R1) = 4 + 400 + 40 + 5, "A83-10-03-o4");
         Assert (F1 (R1) = 1 + 200 + 10 + 5, "A83-10-03-o1-again");
      end;

      Put_Line ("OK_10_GENERICS");
   end Test_Generics_10;

begin
   Test_Scalars_01;
   Test_Records_Saved_02;
   Test_Attrs_Rep_UC_04_11;
   Test_Generics_10;
   Put_Line ("AUDIT_48_TGRE_OK");
end Audit_48_Types_Gen_Rep_Elab;
