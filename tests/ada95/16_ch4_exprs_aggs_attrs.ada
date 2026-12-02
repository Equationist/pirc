with Ada.Text_IO; use Ada.Text_IO;

procedure Test_16_Ch4_Exprs_Aggs_Attrs is
   -- 3 & 4. Array subtypes & OOP hierarchy
   type Int_Arr is array (Integer range <>) of Integer;
   subtype S3 is Int_Arr (1 .. 3);
   subtype S3_10 is Int_Arr (10 .. 12);
   subtype S5 is Int_Arr (1 .. 5);

   package OOP is
      type Root is tagged record
         R : Integer := 1;
      end record;
      type Child is new Root with record
         C : Integer := 2;
      end record;
      type Grandchild is new Child with record
         G : Integer := 3;
      end record;
   end OOP;

   -- 4 & 5. Discriminated / variant record
   type Var_Rec (D : Boolean := False) is record
      Common : Integer;
      case D is
         when False =>
            A : Integer;
         when True =>
            B : Integer;
      end case;
   end record;
   subtype Var_True is Var_Rec (True);
   subtype Var_False is Var_Rec (False);

   -- 6. 2D character array
   type Grid2x3 is array (1 .. 2, 1 .. 3) of Character;

   -- 7. Dynamic constrained array type
   procedure Check_Dyn_Arr (Lo, Hi : Integer; Tag : String) is
      type D_Arr is array (Lo .. Hi) of Integer;
   begin
      Put_Line (Tag & "=" & Integer'Image (D_Arr'First) & ","
                & Integer'Image (D_Arr'Last) & ","
                & Integer'Image (D_Arr'Length));
   end Check_Dyn_Arr;

   -- 9. Subtypes for 'Val, 'Value, 'Width, fixed-point 'Image
   subtype Small_Int is Integer range 1 .. 10;
   subtype S1_9 is Integer range 1 .. 9;
   subtype S_Neg is Integer range -10 .. 5;
   subtype S_Null is Integer range 10 .. 5;

   type Color is (Red, Green, Blue, Yellow);
   subtype Mid_Color is Color range Green .. Blue;
   subtype Null_Color is Color range Blue .. Green;

   type Money is delta 0.01 digits 9;
   type Fix is delta 0.25 range -10.0 .. 10.0;

   -- Locals
   X  : Integer := 3;
   S10 : constant String := "a" & "b" & "c" & "d" & "e" & "f" & "g" & "h" & "i" & "j";
   SC_F : constant Boolean := False and then (1 / 0 = 0);
   SC_T : constant Boolean := True or else (1 / 0 = 0);

   A3    : Int_Arr (1 .. 3) := (10, 20, 30);
   A3_10 : Int_Arr (10 .. 12) := (100, 200, 300);
   A5    : Int_Arr (1 .. 5) := (1, 2, 3, 4, 5);
   Slid  : S3;

   V_Pos : Var_Rec := (False, 5, 99);
   V_Oth : Var_Rec := (D => True, Common => 1, others => 42);
   V_U   : Var_Rec := V_Oth;

   Named_Slide : S3_10 := (1 => 10, 2 => 20, 3 => 30);
   G23         : Grid2x3 := ("ABC", "DEF");

   Zero_F : Float := 0.0;
   Neg_Z  : Float := -0.0;
   F_CS   : Float;
begin
   -- 1. Long chained + and &
   Put_Line ("CHAIN_ADD=" & Integer'Image (X + X + X + X + X + X + X + X + X + X));
   Put_Line ("CHAIN_CAT=" & S10);

   -- 2. Static short-circuit
   Put_Line ("SC=" & Boolean'Image (SC_F) & "," & Boolean'Image (SC_T));

   -- 3. Array conversion length check, sliding, qualified exact bounds, class-wide downcast
   Slid := S3 (A3_10);
   Put_Line ("SLIDE_CONV=" & Integer'Image (Slid'First) & ","
             & Integer'Image (Slid'Last) & "," & Integer'Image (Slid (2)));

   begin
      declare
         Bad : S3 := S3 (A5);
      begin
         Put_Line ("ARR_CONV_CE=FAIL" & Integer'Image (Bad (1)));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("ARR_CONV_CE=OK");
   end;

   begin
      declare
         Bad_Q : S3 := S3'(A3_10);
      begin
         Put_Line ("QUAL_BOUNDS_CE=FAIL" & Integer'Image (Bad_Q (1)));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("QUAL_BOUNDS_CE=OK");
   end;

   declare
      R_CW : OOP.Root'Class := OOP.Root'(R => 10);
      G_CW : OOP.Root'Class := OOP.Grandchild'(R => 10, C => 20, G => 30);
      C_Ok : OOP.Child'Class := OOP.Child'Class (G_CW);
   begin
      Put_Line ("CW_DOWN_OK=" & Integer'Image (C_Ok.C));
      begin
         declare
            C_Bad : OOP.Child'Class := OOP.Child'Class (R_CW);
         begin
            Put_Line ("CW_DOWN_CE=FAIL" & Integer'Image (C_Bad.C));
         end;
      exception
         when Constraint_Error =>
            Put_Line ("CW_DOWN_CE=OK");
      end;
   end;

   -- 4. Membership tests
   Put_Line ("MEM_ARR=" & Boolean'Image (A3 in S3_10) & ","
             & Boolean'Image (A5 in S3) & ","
             & Boolean'Image (A3 in S3));
   Put_Line ("MEM_REC=" & Boolean'Image (V_U in Var_True) & ","
             & Boolean'Image (V_U in Var_False));

   -- 5. Variant record aggregates
   Put_Line ("VAR_POS=" & Boolean'Image (V_Pos.D) & ","
             & Integer'Image (V_Pos.Common) & "," & Integer'Image (V_Pos.A));
   Put_Line ("VAR_OTH=" & Boolean'Image (V_Oth.D) & ","
             & Integer'Image (V_Oth.Common) & "," & Integer'Image (V_Oth.B));

   -- 6. Array aggregates: short positional CE, named sliding, 2D string sub-aggregates
   begin
      declare
         N : Integer := 3;
         subtype Dyn3 is Int_Arr (1 .. N);
         Bad_A : Dyn3 := (10, 20);
      begin
         Put_Line ("SHORT_AGG_CE=FAIL" & Integer'Image (Bad_A'Length));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("SHORT_AGG_CE=OK");
   end;

   Put_Line ("NAMED_SLIDE=" & Integer'Image (Named_Slide (10)) & ","
             & Integer'Image (Named_Slide (11)) & ","
             & Integer'Image (Named_Slide (12)));
   Put_Line ("GRID=" & G23 (1, 1) & G23 (1, 3) & G23 (2, 1) & G23 (2, 3));

   -- 7. Dynamic constrained array type attributes
   Check_Dyn_Arr (4, 8, "DYN_ARR");
   Check_Dyn_Arr (8, 4, "DYN_EMPTY");

   -- 8. Float attributes
   Put_Line ("FLT_SUCC_PRED="
             & Boolean'Image (Float'Succ (-1.0) > -1.0
                              and then Float'Pred (-1.0) < -1.0
                              and then Float'Pred (Float'Succ (-1.0)) = -1.0
                              and then Float'Succ (0.0) > 0.0
                              and then Float'Pred (0.0) < 0.0));
   Put_Line ("UNBIASED="
             & Boolean'Image (Float'Unbiased_Rounding (2.5) = 2.0
                              and then Float'Unbiased_Rounding (-2.5) = -2.0
                              and then Float'Unbiased_Rounding (3.5) = 4.0
                              and then Float'Unbiased_Rounding (-3.5) = -4.0));
   Put_Line ("REMAINDER="
             & Boolean'Image (Float'Remainder (5.0, 2.0) = 1.0
                              and then Float'Remainder (7.0, 4.0) = -1.0));
   begin
      declare
         Bad_R : Float := Float'Remainder (5.0, Zero_F);
      begin
         Put_Line ("REM_ZERO_CE=FAIL" & Boolean'Image (Bad_R = 0.0));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("REM_ZERO_CE=OK");
   end;

   F_CS := Float'Copy_Sign (1.0, Neg_Z);
   Put_Line ("COPY_SIGN=" & Boolean'Image (F_CS = -1.0 and then F_CS < 0.0));
   Put_Line ("FLT_EXP=" & Integer'Image (Float'Exponent (8.0)) & ","
             & Integer'Image (Float'Exponent (0.0)));
   Put_Line ("FLT_FRAC=" & Boolean'Image (Float'Fraction (8.0) = 0.5));
   Put_Line ("FLT_SCALE=" & Boolean'Image (Float'Scaling (1.5, 3) = 12.0));
   Put_Line ("FLT_LEAD=" & Boolean'Image (Float'Leading_Part (3.75, 2) = 3.0));
   Put_Line ("FLT_ADJ=" & Boolean'Image (Float'Adjacent (1.0, 2.0) = Float'Succ (1.0)
             and then Float'Adjacent (1.0, 0.0) = Float'Pred (1.0)));
   Put_Line ("FLT_MACH=" & Boolean'Image (Float'Machine (1.5) = 1.5));
   Put_Line ("FLT_COMP=" & Boolean'Image (Float'Compose (0.75, 4) = 12.0));

   -- 9. 'Val/'Value on subtype (checks S'Base), 'Width, Character/Integer/Float 'Image/'Value, fixed 'Image
   Put_Line ("BASE_VAL=" & Integer'Image (Small_Int'Val (50)) & ","
             & Integer'Image (Small_Int'Value ("50")) & ","
             & Color'Image (Mid_Color'Val (0)) & ","
             & Color'Image (Mid_Color'Value ("RED")));
   Put_Line ("WIDTH=" & Integer'Image (S1_9'Width) & ","
             & Integer'Image (S_Neg'Width) & ","
             & Integer'Image (S_Null'Width) & ","
             & Integer'Image (Mid_Color'Width) & ","
             & Integer'Image (Null_Color'Width));
   Put_Line ("CHAR_IMG=" & Character'Image (ASCII.LF) & ","
             & Character'Image (ASCII.NUL) & ","
             & Character'Image ('A'));
   Put_Line ("CHAR_VAL=" & Character'Image (Character'Value ("  'A'  ")) & ","
             & Boolean'Image (Character'Value ("LF") = ASCII.LF));
   begin
      declare
         C : Character := Character'Value ("BOGUS");
      begin
         Put_Line ("CHAR_VAL_CE=FAIL" & Character'Image (C));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("CHAR_VAL_CE=OK");
   end;

   Put_Line ("INT_VAL=" & Integer'Image (Integer'Value ("16#FF#")) & ","
             & Integer'Image (Integer'Value ("1E3")));
   begin
      declare
         F : Float := Float'Value ("1.5 junk");
      begin
         Put_Line ("FLT_VAL_CE=FAIL" & Boolean'Image (F = 0.0));
      end;
   exception
      when Constraint_Error =>
         Put_Line ("FLT_VAL_CE=OK");
   end;

   Put_Line ("FIX_IMG=" & Money'Image (12.34) & "," & Money'Image (-0.05) & "," & Fix'Image (2.5));
end Test_16_Ch4_Exprs_Aggs_Attrs;
