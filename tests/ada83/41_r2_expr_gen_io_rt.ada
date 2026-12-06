-- Round-2 Regression Test 41: Derived Generic Formal Scalars (C3),
-- Single-Eval/Renaming Access Constraints (H4-H5), Nested Comp Meta (H6),
-- Fixed Div Named Params & Gen Attr Conv (H15-H16), Nested Gen in Body (H17),
-- Float/Fixed/Seq/Direct IO (H26-H29, M1-M3), Frontend Legality (M14,M17,M19,M21b,#15).
with Text_IO; use Text_IO;
with Sequential_IO;
with Direct_IO;
procedure Test_41_R2_Expr_Gen_IO is
   -- Basic declarative items first (Ada 83 LRM 3.9)
   type My_Fix is delta 0.125 range -10.0 .. 10.0;
   type Int_Arr is array (Positive range <>) of Integer;
   type Arr_Acc is access Int_Arr;
   type Holder (Len : Positive := 2) is record
      P : Arr_Acc (1 .. Len);
   end record;
   type H_Arr is array (1 .. 2) of Holder;
   HA     : H_Arr;
   HC     : Holder (2);
   P_Ren  : Arr_Acc renames HC.P;
   Calls  : Integer := 0;
   Raised : Integer := 0;

   -- [H26, H27, H28, M3] Float_IO / Fixed_IO types & instantiations
   type Dec2 is delta 0.01 range -100.0 .. 100.0;
   package Flt_IO is new Float_IO (Float);
   package Fix_IO is new Fixed_IO (Dec2);

   -- [C3] Derived types of generic formal scalars
   generic
      type GI is range <>;
      type GFl is digits <>;
      type GFx is delta <>;
   package Gen_Der_C3 is
      type DI is new GI;
      type DFl is new GFl;
      type DFx is new GFx;
      procedure Check;
   end Gen_Der_C3;

   -- [H17] Generic package body instantiating spec-declared nested generic
   generic
      K : Integer;
   package Outer_H17 is
      generic
         D : Integer;
      function Inner_F return Integer;
      function Run return Integer;
   end Outer_H17;

   -- [M19] Hidden outer non-overloadable decl must not suppress use-visible subp
   package Vis_P is
      function Foo (X : Integer) return Integer;
   end Vis_P;

   -- [M21b] Chained renaming of "=" through identifier alias
   package Eq_P is
      type Lim is limited private;
      procedure Init (L : out Lim; V : Integer);
      function "=" (A, B : Lim) return Boolean;
      function Alias_Eq (A, B : Lim) return Boolean renames "=";
   private
      type Lim is new Integer;
   end Eq_P;

   package body Gen_Der_C3 is
      procedure Check is
         X : DI := DI'Last;
         Y : DFl := 1.25;
         Z : DFx := 1.5;
         N : Integer;
      begin
         if DI'First /= DI (GI'First) or DI'Last /= DI (GI'Last)
           or X /= DI (GI'Last)
         then
            Put_Line ("FAIL C3 DI");
            raise Program_Error;
         end if;
         if DFl'Digits /= GFl'Digits or Y /= 1.25 then
            Put_Line ("FAIL C3 DFl");
            raise Program_Error;
         end if;
         if Float (DFx'Delta) /= Float (GFx'Delta)
           or Float (DFx'Small) /= Float (GFx'Small)
           or Z /= 1.5
         then
            Put_Line ("FAIL C3 DFx");
            raise Program_Error;
         end if;
         -- [H16] Converting generic formal real attributes to Integer
         N := Integer (GFx'Large);
         if N < 1 then
            Put_Line ("FAIL H16");
            raise Program_Error;
         end if;
      end Check;
   end Gen_Der_C3;

   package Inst_C3 is new Gen_Der_C3 (Long_Integer, Long_Float, My_Fix);

   package body Outer_H17 is
      Body_Secret : Integer := K * 10;
      function Body_Add (X : Integer) return Integer is
      begin
         return Body_Secret + X;
      end Body_Add;
      function Inner_F return Integer is
      begin
         return Body_Add (D);
      end Inner_F;
      function Inst_In_Body is new Inner_F (7);
      function Run return Integer is
      begin
         return Inst_In_Body;
      end Run;
   end Outer_H17;

   package Inst_H17 is new Outer_H17 (4);

   package body Vis_P is
      function Foo (X : Integer) return Integer is
      begin
         return X + 5;
      end Foo;
   end Vis_P;

   package body Eq_P is
      procedure Init (L : out Lim; V : Integer) is begin L := Lim (V); end;
      function "=" (A, B : Lim) return Boolean is begin return Integer (A) = Integer (B); end;
   end Eq_P;

   function Next_Idx return Integer is
   begin
      Calls := Calls + 1;
      return 1;
   end Next_Idx;

   procedure Set_Acc (X : in out Arr_Acc) is
   begin
      X := new Int_Arr'(1 => 10, 2 => 20, 3 => 30);
   end Set_Acc;

   generic
      Obj : in out Arr_Acc;
   procedure Gen_Assign;
   procedure Gen_Assign is
   begin
      Obj := new Int_Arr'(1 => 1, 2 => 2, 3 => 3);
   end Gen_Assign;

   procedure Do_Gen is new Gen_Assign (HC.P);

   -- [H6] Nested subprogram capturing record comp / array elem dynamic subtype
   procedure Test_H6 (N : Integer) is
      type Dyn_Rec is record
         V : Integer range 1 .. N;
      end record;
      type Dyn_Arr is array (1 .. 2) of Integer range 1 .. N;
      R : Dyn_Rec := (V => 1);
      A : Dyn_Arr := (1, 1);
      Got_CE : Integer := 0;
      procedure Inner is
      begin
         begin
            R.V := N + 1;
         exception
            when Constraint_Error => Got_CE := Got_CE + 1;
         end;
         begin
            A (1) := N + 1;
         exception
            when Constraint_Error => Got_CE := Got_CE + 1;
         end;
      end Inner;
   begin
      Inner;
      if Got_CE /= 2 then
         Put_Line ("FAIL H6=" & Integer'Image (Got_CE));
         raise Program_Error;
      end if;
   end Test_H6;

   -- [H29, M1, M2] Dynamic constrained array & record-with-dyn-array Seq/Dir IO
   procedure Test_Dyn_IO (N : Positive) is
      subtype Dyn_A is Int_Arr (1 .. N);
      type Dyn_Rec is record
         Tag : Integer;
         Arr : Dyn_A;
      end record;
      package S_IO is new Sequential_IO (Dyn_A);
      package D_IO is new Direct_IO (Dyn_Rec);
      SF : S_IO.File_Type;
      DF : D_IO.File_Type;
      A_In : Dyn_A := (others => 7);
      A_Out : Dyn_A := (others => 0);
      R1 : Dyn_Rec := (Tag => 11, Arr => (others => 3));
      R2 : Dyn_Rec := (Tag => 22, Arr => (others => 4));
      RR : Dyn_Rec;
      Nm : constant String := "/tmp/r2_41_dio.bin";
   begin
      A_In (N) := 99;
      S_IO.Create (SF, S_IO.Out_File, "");
      S_IO.Write (SF, A_In);
      S_IO.Reset (SF, S_IO.In_File);
      S_IO.Read (SF, A_Out);
      S_IO.Close (SF);
      if A_Out (1) /= 7 or A_Out (N) /= 99 then
         Put_Line ("FAIL H29 SeqIO");
         raise Program_Error;
      end if;

      D_IO.Create (DF, D_IO.Inout_File, Nm);
      D_IO.Write (DF, R1, 1);
      D_IO.Write (DF, R2, 2);
      D_IO.Close (DF);
      D_IO.Open (DF, D_IO.In_File, Nm);
      if Integer (D_IO.Size (DF)) /= 2 or D_IO.End_Of_File (DF) then
         Put_Line ("FAIL M2 DirectIO Size");
         D_IO.Delete (DF);
         raise Program_Error;
      end if;
      D_IO.Read (DF, RR, 2);
      D_IO.Delete (DF);
      if RR.Tag /= 22 or RR.Arr (N) /= 4 then
         Put_Line ("FAIL M1 DirectIO Read");
         raise Program_Error;
      end if;
   end Test_Dyn_IO;

   -- [Static #15] parphase select + declare with record pragma
   procedure Test_Select_Rec_Pragma is
      task T is
         entry Go;
      end T;
      task body T is
      begin
         select
            accept Go do
               declare
                  type Local_R is record
                     X : Integer;
                     pragma Page;
                  end record;
                  LR : Local_R := (X => 5);
               begin
                  if LR.X /= 5 then raise Program_Error; end if;
               end;
            end Go;
         end select;
      end T;
   begin
      T.Go;
   end Test_Select_Rec_Pragma;

   -- [M14, M17, H15] Case on slice, universal_real mul/div, fixed "/" named
   procedure Test_M14_M17_H15 is
      subtype Small is Integer range 1 .. 3;
      type S_Arr is array (1 .. 5) of Small;
      SA : S_Arr := (1, 2, 3, 2, 1);
      Hit : Integer := 0;
      F1 : My_Fix := 4.0;
      F2 : My_Fix := 2.0;
      Q1, Q2 : My_Fix;
      U1 : My_Fix;
   begin
      case SA (2 .. 4) (3) is
         when 1 => Hit := 1;
         when 2 => Hit := 2;
         when 3 => Hit := 3;
      end case;
      if Hit /= 3 then
         Put_Line ("FAIL M14");
         raise Program_Error;
      end if;
      -- [H15] Reversed named parameter association on universal_fixed "/"
      Q1 := My_Fix ("/" (Right => F2, Left => F1));
      Q2 := My_Fix ("/" (Left => F1, Right => F2));
      if Q1 /= 2.0 or Q2 /= 2.0 then
         Put_Line ("FAIL H15");
         raise Program_Error;
      end if;
      -- [M17] universal_real * and / assigned/compared to fixed-point
      U1 := 3.0 / 2.0;
      if U1 /= 1.5 or U1 /= 0.75 * 2.0 then
         Put_Line ("FAIL M17");
         raise Program_Error;
      end if;
   end Test_M14_M17_H15;

   -- [M19] Inner block hides outer variable Foo; use Vis_P exposes function Foo
   procedure Test_M19 is
      Foo : Integer := 99;
   begin
      declare
         use Vis_P;
         function Foo (A, B : Integer) return Integer is
         begin
            return A + B;
         end Foo;
      begin
         if Foo (10) /= 15 or Foo (2, 3) /= 5 then
            Put_Line ("FAIL M19");
            raise Program_Error;
         end if;
      end;
      if Foo /= 99 then raise Program_Error; end if;
   end Test_M19;

   -- [H26, H27, H28, M3] Float_IO & Fixed_IO formatting and lexing
   procedure Test_Real_IO is
      FV : Float;
      XV : Dec2;
      Last : Positive;
      Buf  : String (1 .. 10);
      Short_Buf : String (1 .. 4);
      Got_LE : Boolean := False;
   begin
      -- H26: base-10 fractional leading zero
      Flt_IO.Get ("10#1.05#", FV, Last);
      if abs (FV - 1.05) > 0.001 then
         Put_Line ("FAIL H26 Flt");
         raise Program_Error;
      end if;
      Fix_IO.Get ("10#1.05#", XV, Last);
      if XV /= 1.05 then
         Put_Line ("FAIL H26 Fix");
         raise Program_Error;
      end if;
      -- H27: scientific notation rounding when Int_Len = Tot_D
      Fix_IO.Put (Buf, 12.90, Aft => 1, Exp => 1);
      if Buf /= "    1.3E+1" then
         Put_Line ("FAIL H27 Buf=[" & Buf & "]");
         raise Program_Error;
      end if;
      -- H28: Field'Last into short string raises Layout_Error (no SIGSEGV)
      begin
         Fix_IO.Put (Short_Buf, 1.25, Aft => Field'Last, Exp => 0);
         Put_Line ("FAIL H28 expected Layout_Error");
         raise Program_Error;
      exception
         when Layout_Error => Got_LE := True;
      end;
      if not Got_LE then raise Program_Error; end if;
      -- M3: negative value rounding to zero keeps '-'
      Fix_IO.Put (Buf, -0.01, Aft => 1, Exp => 0);
      if Buf /= "      -0.0" then
         Put_Line ("FAIL M3 Buf=[" & Buf & "]");
         raise Program_Error;
      end if;
   end Test_Real_IO;

begin
   Inst_C3.Check;

   -- H4 + H5
   HA (Next_Idx).P := new Int_Arr'(1 => 5, 2 => 6);
   if Calls /= 1 then raise Program_Error; end if;
   begin
      Set_Acc (HA (Next_Idx).P);
      raise Program_Error;
   exception
      when Constraint_Error => Raised := Raised + 1;
   end;
   if Calls /= 2 then raise Program_Error; end if;
   begin
      P_Ren := new Int_Arr'(1 => 1, 2 => 2, 3 => 3);
      raise Program_Error;
   exception
      when Constraint_Error => Raised := Raised + 1;
   end;
   P_Ren := new Int_Arr'(1 => 11, 2 => 22);
   if HC.P (1) /= 11 or HC.P (2) /= 22 then raise Program_Error; end if;
   begin
      Do_Gen;
      raise Program_Error;
   exception
      when Constraint_Error => Raised := Raised + 1;
   end;
   if Raised /= 3 then raise Program_Error; end if;

   Test_H6 (5);
   if Inst_H17.Run /= 47 then raise Program_Error; end if;
   Test_Dyn_IO (4);
   Test_Select_Rec_Pragma;
   Test_M14_M17_H15;
   Test_M19;
   Test_Real_IO;

   -- M21b: Renaming of "=" (RM83 6.7(4) / B67004A: direct operator "=" rename + identifier alias)
   declare
      L1, L2 : Eq_P.Lim;
      function "=" (A, B : Eq_P.Lim) return Boolean renames Eq_P."=";
   begin
      Eq_P.Init (L1, 7);
      Eq_P.Init (L2, 7);
      if not (L1 = L2) or else not Eq_P.Alias_Eq (L1, L2) then
         Put_Line ("FAIL M21b");
         raise Program_Error;
      end if;
   end;

   Put_Line ("R2_41_EXPR_GEN_IO_OK");
end Test_41_R2_Expr_Gen_IO;
