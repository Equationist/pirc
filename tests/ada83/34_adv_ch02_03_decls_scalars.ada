-- Adversarial Regression Suite 34: Chapters 2 & 3 (Lexical, Decls, Types, Scalars)
-- Covers all 30 bugs from reg_groups/34_ch02_03.txt:
--   LEX-001, LEX-003,
--   ADV-03-01, ADV-03-02, ADV-03-03, ADV-03-04, ADV-03-05, ADV-03-06, ADV-03-07,
--   ADV-3.4-01, ADV-3.3-02, ADV-3.3-03, ADV-3.4-04,
--   ADV-03-5-5-VAL-UNIV-OVF, ADV-03-5-4-CONV-UNIV-OVF, ADV-03-5-5-POS-UNIV-CLAMP,
--   FLT-01, FLT-02, FLT-03, FLT-04, FLT-05, FLT-06, FLT-07,
--   FIX-01, FIX-02, FIX-03, FIX-04, FIX-05, FIX-06, FIX-07

-- Library units for ADV-03-06
package Adv34_Cnt06 is
   Calls : Integer := 0;
   function Next_Hi return Integer;
end Adv34_Cnt06;

package body Adv34_Cnt06 is
   function Next_Hi return Integer is
   begin
      Calls := Calls + 1;
      if Calls = 1 then
         return 5;
      else
         return 2;
      end if;
   end Next_Hi;
end Adv34_Cnt06;

with Adv34_Cnt06;
pragma Elaborate (Adv34_Cnt06);
package Adv34_Pkg06 is
   A : Integer range 1 .. Adv34_Cnt06.Next_Hi := 1;
end Adv34_Pkg06;

-- Library unit for ADV-03-07 (must compile cleanly without ICE / invalid PIR;
-- intentionally not with'd by main since elaborating it raises Program_Error)
package Adv34_Pkg07 is
   function F return Integer;
   C : constant Integer := F;
end Adv34_Pkg07;

-- Library unit for ADV-3.3-02
package Adv34_Pkg3302 is
   N : Integer := 5;
   subtype Dyn_Sub is Integer range 1 .. N;
   type Arr is array (Integer range <>) of Integer;
   subtype Dyn_Arr is Arr (1 .. N);
   type Rec (D : Integer := 1) is record
      Val : Integer := 0;
   end record;
   subtype Dyn_Rec is Rec (N);
   function Get_Sub_Last return Integer;
end Adv34_Pkg3302;

package body Adv34_Pkg3302 is
   function Get_Sub_Last return Integer is
   begin
      return Dyn_Sub'Last;
   end Get_Sub_Last;
begin
   N := 10;
end Adv34_Pkg3302;

with Text_IO; use Text_IO;
with Adv34_Cnt06, Adv34_Pkg06, Adv34_Pkg3302;

procedure Adv34_Ch02_03_Decls_Scalars is

   Failed : Boolean := False;

   procedure Fail (Msg : String) is
   begin
      Put_Line ("FAIL: " & Msg);
      Failed := True;
   end Fail;

   -- 1. LEX-001: Overflowing >984-digit numeric literals must raise, never yield 0
   procedure Test_Lex_001 is
      type Fx is delta 0.125 range -100.0 .. 100.0;
      I      : Integer    := 42;
      LF     : Long_Float := 42.0;
      X      : Fx         := 1.0;
      Raised : Boolean;
   begin
      Raised := False;
      begin
         I := 1E1000;
      exception
         when Constraint_Error | Numeric_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("LEX-001: 1E1000 did not raise, I=" & Integer'Image (I));
      end if;

      Raised := False;
      begin
         I := 2#1#E4000;
      exception
         when Constraint_Error | Numeric_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("LEX-001: 2#1#E4000 did not raise, I=" & Integer'Image (I));
      end if;

      Raised := False;
      begin
         LF := 1.0E1000;
      exception
         when Constraint_Error | Numeric_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("LEX-001: 1.0E1000 (Long_Float) did not raise");
      end if;

      Raised := False;
      begin
         X := 1.0E1000;
      exception
         when Constraint_Error | Numeric_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("LEX-001: 1.0E1000 (Fixed) did not raise");
      end if;
   end Test_Lex_001;

   -- 2. LEX-003: Pragmas after semicolons in select alternatives
   procedure Test_Lex_003 is
      task Tk is
         entry E1 (V : out Integer);
      end Tk;
      Res : Integer := 0;

      task body Tk is
      begin
         select
            accept E1 (V : out Integer) do
               V := 77;
            end E1;
            pragma Page;
         or
            terminate;
         end select;
      end Tk;
   begin
      Tk.E1 (Res);
      if Res /= 77 then
         Fail ("LEX-003: expected 77, got" & Integer'Image (Res));
      end if;
   end Test_Lex_003;

   -- 3. ADV-03-01: Multi-identifier constrained record object declaration
   procedure Test_Adv_03_01 is
      Cnt : Integer := 0;
      type Rec (D : Integer := 1) is record
         V : Integer := 0;
      end record;
      function Next_Val return Integer is
      begin
         Cnt := Cnt + 1;
         return Cnt;
      end Next_Val;
   begin
      declare
         A, B   : Rec (Next_Val);
         Raised : Boolean;
      begin
         if A.D /= 1 or else B.D /= 2 then
            Fail ("ADV-03-01: A.D=" & Integer'Image (A.D)
                  & " B.D=" & Integer'Image (B.D));
         end if;

         begin
            A := (D => 1, V => 11);
            if A.V /= 11 then
               Fail ("ADV-03-01: A.V /= 11");
            end if;
         exception
            when Constraint_Error =>
               Fail ("ADV-03-01: A := (1, 11) raised CE");
         end;

         Raised := False;
         begin
            A := (D => 2, V => 22);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("ADV-03-01: A := (2, 22) missed CE");
         end if;

         begin
            B := (D => 2, V => 22);
            if B.V /= 22 then
               Fail ("ADV-03-01: B.V /= 22");
            end if;
         exception
            when Constraint_Error =>
               Fail ("ADV-03-01: B := (2, 22) raised CE");
         end;

         Raised := False;
         begin
            B := (D => 1, V => 11);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("ADV-03-01: B := (1, 11) missed CE");
         end if;
      end;
   end Test_Adv_03_01;

   -- 4. ADV-03-02: Multi-identifier constrained access object declarations
   procedure Test_Adv_03_02 is
      C1 : Integer := 0;
      C2 : Integer := 1;
      type Rec (D : Integer := 1) is record
         V : Integer := 0;
      end record;
      type Acc_Rec is access Rec;
      type Arr is array (Integer range <>) of Integer;
      type Acc_Arr is access Arr;

      function Next_D return Integer is
      begin
         C1 := C1 + 1;
         return C1;
      end Next_D;

      function Next_Len return Integer is
      begin
         C2 := C2 + 2;
         return C2;
      end Next_Len;
   begin
      declare
         A, B   : Acc_Rec (Next_D);
         P, Q   : Acc_Arr (1 .. Next_Len);
         Raised : Boolean;
      begin
         begin
            A := new Rec (1);
         exception
            when Constraint_Error =>
               Fail ("ADV-03-02: A := new Rec (1) raised CE");
         end;

         Raised := False;
         begin
            A := new Rec (2);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("ADV-03-02: A := new Rec (2) missed CE");
         end if;

         begin
            B := new Rec (2);
         exception
            when Constraint_Error =>
               Fail ("ADV-03-02: B := new Rec (2) raised CE");
         end;

         Raised := False;
         begin
            B := new Rec (1);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("ADV-03-02: B := new Rec (1) missed CE");
         end if;

         begin
            P := new Arr (1 .. 3);
         exception
            when Constraint_Error =>
               Fail ("ADV-03-02: P := new Arr (1..3) raised CE");
         end;

         Raised := False;
         begin
            P := new Arr (1 .. 5);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("ADV-03-02: P := new Arr (1..5) missed CE");
         end if;

         begin
            Q := new Arr (1 .. 5);
         exception
            when Constraint_Error =>
               Fail ("ADV-03-02: Q := new Arr (1..5) raised CE");
         end;

         Raised := False;
         begin
            Q := new Arr (1 .. 3);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("ADV-03-02: Q := new Arr (1..3) missed CE");
         end if;
      end;
   end Test_Adv_03_02;

   -- 5. ADV-03-03: Multi-id scalar range on out / in out copy-back
   procedure Test_Adv_03_03 is
      C : Integer := 0;

      function Next_Hi return Integer is
      begin
         C := C + 1;
         if C = 1 then
            return 2;
         else
            return 5;
         end if;
      end Next_Hi;

      procedure Set_Out (X : out Integer; V : Integer) is
      begin
         X := V;
      end Set_Out;

      procedure Set_InOut (X : in out Integer; V : Integer) is
      begin
         X := V;
      end Set_InOut;
   begin
      declare
         A, B   : Integer range 1 .. Next_Hi := 1;
         Raised : Boolean;
      begin
         Raised := False;
         begin
            Set_Out (A, 4);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("ADV-03-03: Set_Out(A, 4) missed CE");
         end if;

         Raised := False;
         begin
            Set_InOut (A, 4);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("ADV-03-03: Set_InOut(A, 4) missed CE");
         end if;

         begin
            Set_Out (B, 4);
            if B /= 4 then
               Fail ("ADV-03-03: B /= 4 after Set_Out");
            end if;
         exception
            when Constraint_Error =>
               Fail ("ADV-03-03: Set_Out(B, 4) raised CE");
         end;
      end;
   end Test_Adv_03_03;

   -- 6. ADV-03-04: Multi-id anonymous array with dynamic component subtype
   procedure Test_Adv_03_04 is
      CF : Integer := 0;
      CG : Integer := 0;

      function Next_F return Integer is
      begin
         CF := CF + 1;
         if CF = 1 then
            return 2;
         else
            return 4;
         end if;
      end Next_F;

      function Next_G return Integer is
      begin
         CG := CG + 1;
         if CG = 1 then
            return 5;
         else
            return 2;
         end if;
      end Next_G;
   begin
      declare
         A, B   : array (1 .. Next_F) of Integer range 1 .. Next_G
                    := (others => 1);
         Raised : Boolean;
      begin
         if A'Length /= 2 or else B'Length /= 4 then
            Fail ("ADV-03-04: lengths " & Integer'Image (A'Length)
                  & " " & Integer'Image (B'Length));
         end if;

         begin
            A (1) := 4;
            if A (1) /= 4 then
               Fail ("ADV-03-04: A(1) /= 4");
            end if;
         exception
            when Constraint_Error =>
               Fail ("ADV-03-04: A(1) := 4 raised CE");
         end;

         Raised := False;
         begin
            A (1) := 6;
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("ADV-03-04: A(1) := 6 missed CE");
         end if;

         Raised := False;
         begin
            B (1) := 3;
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("ADV-03-04: B(1) := 3 missed CE");
         end if;
      end;
   end Test_Adv_03_04;

   -- 7. ADV-03-05: Local dynamic object range not re-evaluated in nested subp
   procedure Test_Adv_03_05 is
      Calls : Integer := 0;
      function Next_Hi return Integer is
      begin
         Calls := Calls + 1;
         if Calls = 1 then
            return 5;
         else
            return 2;
         end if;
      end Next_Hi;
   begin
      declare
         S      : Integer range 1 .. Next_Hi := 1;
         Raised : Boolean;
         procedure Set_S (V : Integer) is
         begin
            S := V;
         end Set_S;
      begin
         if Calls /= 1 then
            Fail ("ADV-03-05: Calls after elab =" & Integer'Image (Calls));
         end if;

         begin
            Set_S (4);
            if S /= 4 or else Calls /= 1 then
               Fail ("ADV-03-05: Set_S(4) bad S/Calls");
            end if;
         exception
            when Constraint_Error =>
               Fail ("ADV-03-05: Set_S(4) raised CE");
         end;

         Raised := False;
         begin
            Set_S (6);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised or else Calls /= 1 then
            Fail ("ADV-03-05: Set_S(6) missed CE or re-evaluated");
         end if;
      end;
   end Test_Adv_03_05;

   -- 8. ADV-03-06: Library package dynamic object range not re-evaluated
   procedure Test_Adv_03_06 is
      Raised : Boolean;
   begin
      if Adv34_Cnt06.Calls /= 1 then
         Fail ("ADV-03-06: Calls after elab ="
               & Integer'Image (Adv34_Cnt06.Calls));
      end if;

      begin
         Adv34_Pkg06.A := 4;
         if Adv34_Pkg06.A /= 4 or else Adv34_Cnt06.Calls /= 1 then
            Fail ("ADV-03-06: A := 4 bad value or re-evaluated");
         end if;
      exception
         when Constraint_Error =>
            Fail ("ADV-03-06: A := 4 raised CE");
      end;

      Raised := False;
      begin
         Adv34_Pkg06.A := 6;
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised or else Adv34_Cnt06.Calls /= 1 then
         Fail ("ADV-03-06: A := 6 missed CE or re-evaluated");
      end if;
   end Test_Adv_03_06;

   -- 9. ADV-03-07: Spec constant calling spec function (lib unit compiled above
   --    + local equivalent verifies Program_Error on elaboration per LRM 3.9(8))
   procedure Test_Adv_03_07 is
      Raised : Boolean := False;
   begin
      begin
         declare
            package Local_P07 is
               function F return Integer;
               C : constant Integer := F;
            end Local_P07;
            package body Local_P07 is
               function F return Integer is
               begin
                  return 42;
               end F;
            end Local_P07;
         begin
            if Local_P07.C = 42 then
               Fail ("ADV-03-07: local ABE did not raise Program_Error");
            end if;
         end;
      exception
         when Program_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("ADV-03-07: expected Program_Error");
      end if;
   end Test_Adv_03_07;

   -- 10. ADV-3.4-01: Derived function returning constrained parent array subtype
   procedure Test_Adv_3_4_01 is
      package P is
         type Int_Arr is array (Integer range <>) of Integer;
         subtype IA4 is Int_Arr (1 .. 4);
         function Make_IA4 return IA4;
      end P;
      type D_Con5 is new P.Int_Arr (10 .. 14);
      C5     : D_Con5 := (others => 99);
      V      : Integer := 0;
      Raised : Boolean;

      package body P is
         function Make_IA4 return IA4 is
         begin
            return (10, 20, 30, 40);
         end Make_IA4;
      end P;
   begin
      Raised := False;
      begin
         C5 := Make_IA4;
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("ADV-3.4-01: C5 := Make_IA4 missed CE");
      end if;

      begin
         V := Make_IA4 (1);
         if V /= 10 then
            Fail ("ADV-3.4-01: Make_IA4(1) =" & Integer'Image (V));
         end if;
      exception
         when Constraint_Error =>
            Fail ("ADV-3.4-01: Make_IA4(1) raised CE");
      end;

      if Make_IA4 in D_Con5 then
         Fail ("ADV-3.4-01: Make_IA4 in D_Con5 was True");
      end if;
   end Test_Adv_3_4_01;

   -- 11. ADV-3.3-02: Library-level dynamic subtype bounds frozen across units
   procedure Test_Adv_3_3_02 is
      A      : Adv34_Pkg3302.Dyn_Arr;
      R      : Adv34_Pkg3302.Dyn_Rec;
      X      : Adv34_Pkg3302.Dyn_Sub := 3;
      Raised : Boolean := False;
   begin
      if Adv34_Pkg3302.Get_Sub_Last /= 5 then
         Fail ("ADV-3.3-02: Get_Sub_Last /= 5");
      end if;
      if Adv34_Pkg3302.Dyn_Sub'Last /= 5 then
         Fail ("ADV-3.3-02: Dyn_Sub'Last /= 5");
      end if;
      if A'Last /= 5 then
         Fail ("ADV-3.3-02: Dyn_Arr'Last /= 5");
      end if;
      if R.D /= 5 then
         Fail ("ADV-3.3-02: Dyn_Rec.D /= 5");
      end if;
      begin
         X := 7;
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("ADV-3.3-02: X := 7 missed CE, X=" & Integer'Image (X));
      end if;
   end Test_Adv_3_3_02;

   -- 12. ADV-3.3-03: Generic dynamic subtype bounds frozen for nested subps
   procedure Test_Adv_3_3_03 is
      generic
         Init : Integer;
      procedure G;

      procedure G is
         N : Integer := Init;
         subtype S is Integer range 1 .. N;

         procedure Check is
            X      : S := 1;
            Raised : Boolean := False;
         begin
            if S'Last /= 5 then
               Fail ("ADV-3.3-03: Gen S'Last =" & Integer'Image (S'Last));
            end if;
            begin
               X := 7;
            exception
               when Constraint_Error =>
                  Raised := True;
            end;
            if not Raised then
               Fail ("ADV-3.3-03: X := 7 missed CE, X=" & Integer'Image (X));
            end if;
         end Check;
      begin
         N := 10;
         Check;
      end G;

      procedure Inst is new G (5);
   begin
      Inst;
   end Test_Adv_3_3_03;

   -- 13. ADV-3.4-04: Type conversion from derived generic formal private type
   procedure Test_Adv_3_4_04 is
      generic
         type Formal_T is private;
      package GP is
         type Wrapped is new Formal_T;
      end GP;

      subtype Str4 is String (1 .. 4);
      package I_Int is new GP (Integer);
      package I_Flt is new GP (Float);
      package I_Str is new GP (Str4);

      W_I : I_Int.Wrapped := I_Int.Wrapped (Integer'(42));
      W_F : I_Flt.Wrapped := I_Flt.Wrapped (Float'(3.5));
      W_S : I_Str.Wrapped := I_Str.Wrapped (Str4'("ABCD"));

      Back_I : Integer := Integer (W_I);
      Back_F : Float   := Float (W_F);
      Back_S : Str4    := Str4 (W_S);
   begin
      if Back_I /= 42 then
         Fail ("ADV-3.4-04: Back_I /= 42");
      end if;
      if Back_F /= 3.5 then
         Fail ("ADV-3.4-04: Back_F /= 3.5");
      end if;
      if Back_S /= "ABCD" then
         Fail ("ADV-3.4-04: Back_S /= ABCD");
      end if;
   end Test_Adv_3_4_04;

   -- 14. ADV-03-5-5-VAL-UNIV-OVF: Long_Integer'Val out-of-range univ_int
   procedure Test_Val_Univ_Ovf is
      X      : Long_Integer := 0;
      Raised : Boolean;
   begin
      Raised := False;
      begin
         X := Long_Integer'Val (2 ** 63);
      exception
         when Constraint_Error | Numeric_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("ADV-03-5-5-VAL-UNIV-OVF: Val(2**63) no exc, X="
               & Long_Integer'Image (X));
      end if;

      Raised := False;
      begin
         X := Long_Integer'Val (-2 ** 63 - 1);
      exception
         when Constraint_Error | Numeric_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("ADV-03-5-5-VAL-UNIV-OVF: Val(-2**63-1) no exc, X="
               & Long_Integer'Image (X));
      end if;
   end Test_Val_Univ_Ovf;

   -- 15. ADV-03-5-4-CONV-UNIV-OVF: Long_Integer/Long_Float univ_int conversions
   procedure Test_Conv_Univ_Ovf is
      X      : Long_Integer := 0;
      F      : Long_Float := 0.0;
      Raised : Boolean;
   begin
      Raised := False;
      begin
         X := Long_Integer (2 ** 63);
      exception
         when Constraint_Error | Numeric_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("ADV-03-5-4-CONV-UNIV-OVF: Long_Integer(2**63) no exc");
      end if;

      Raised := False;
      begin
         X := Long_Integer (-2 ** 63 - 1);
      exception
         when Constraint_Error | Numeric_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("ADV-03-5-4-CONV-UNIV-OVF: Long_Integer(-2**63-1) no exc");
      end if;

      F := Long_Float (2 ** 100);
      if F < 1.0E+29 or else F > 2.0E+30 then
         Fail ("ADV-03-5-4-CONV-UNIV-OVF: Long_Float(2**100) saturated");
      end if;
   end Test_Conv_Univ_Ovf;

   -- 16. ADV-03-5-5-POS-UNIV-CLAMP: T'Pos compared with >64-bit univ_int
   procedure Test_Pos_Univ_Clamp is
      Hi : Long_Integer := Long_Integer'Last;
      Lo : Long_Integer := Long_Integer'First;
   begin
      begin
         if Long_Integer'Pos (Hi) = (2 ** 100) then
            Fail ("ADV-03-5-5-POS-UNIV-CLAMP: Pos(Last) = 2**100 was True");
         end if;
      exception
         when Constraint_Error | Numeric_Error =>
            null;
      end;

      begin
         if not (Long_Integer'Pos (Hi) < (2 ** 100)) then
            Fail ("ADV-03-5-5-POS-UNIV-CLAMP: Pos(Last) < 2**100 was False");
         end if;
      exception
         when Constraint_Error | Numeric_Error =>
            null;
      end;

      begin
         if Long_Integer'Pos (Lo) = (-2 ** 100) then
            Fail ("ADV-03-5-5-POS-UNIV-CLAMP: Pos(First) = -2**100 was True");
         end if;
      exception
         when Constraint_Error | Numeric_Error =>
            null;
      end;
   end Test_Pos_Univ_Clamp;

   -- 17. FLT-01: 'Safe_Large/'Safe_Small with 'Size = 64 on <=6-digit float
   procedure Test_Flt_01 is
      type F5 is digits 5;
      for F5'Size use 64;
      X : F5 := 0.0;
   begin
      if F5'Safe_Emax /= 125 then
         Fail ("FLT-01: Safe_Emax =" & Integer'Image (F5'Safe_Emax));
      end if;
      begin
         X := F5'Safe_Large;
         if X <= 0.0 then
            Fail ("FLT-01: Safe_Large <= 0.0");
         end if;
         X := F5'Safe_Small;
         if X <= 0.0 then
            Fail ("FLT-01: Safe_Small <= 0.0");
         end if;
      exception
         when Constraint_Error =>
            Fail ("FLT-01: CE on F5'Safe_Large / F5'Safe_Small");
      end;
   end Test_Flt_01;

   -- 18. FLT-02: Float digits/range compatibility checks on record/array comps
   procedure Test_Flt_02 is
      subtype S4 is Float digits 4 range -10.0 .. 10.0;
      Raised : Boolean;
   begin
      Raised := False;
      begin
         declare
            type R is record
               X : S4 digits 5;
            end record;
            V : R := (X => 0.0);
         begin
            if V.X = 0.0 then
               null;
            end if;
         end;
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("FLT-02: record comp digits 5 missed CE");
      end if;

      Raised := False;
      begin
         declare
            type A is array (1 .. 2) of S4 digits 5;
            V : A := (0.0, 0.0);
         begin
            if V (1) = 0.0 then
               null;
            end if;
         end;
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("FLT-02: array comp digits 5 missed CE");
      end if;

      Raised := False;
      begin
         declare
            type A2 is array (1 .. 2) of S4 range -20.0 .. 20.0;
            V : A2 := (0.0, 0.0);
         begin
            if V (1) = 0.0 then
               null;
            end if;
         end;
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("FLT-02: array comp range -20..20 missed CE");
      end if;
   end Test_Flt_02;

   -- 19. FLT-03: Digits-only subtype inherits frozen dynamic float bounds
   procedure Test_Flt_03 is
      Lo    : Float := -5.0;
      Hi    : Float := 5.0;
      Calls : Integer := 0;
      function Bnd (V : Float) return Float is
      begin
         Calls := Calls + 1;
         return V;
      end Bnd;
   begin
      declare
         subtype Dyn1 is Float range Bnd (Lo) .. Bnd (Hi);
      begin
         Lo := -100.0;
         Hi := 100.0;
         declare
            subtype Dyn2 is Dyn1 digits 3;
         begin
            if Dyn2'First /= -5.0 or else Dyn2'Last /= 5.0 then
               Fail ("FLT-03: Dyn2 bounds not frozen");
            end if;
            if Calls /= 2 then
               Fail ("FLT-03: Calls =" & Integer'Image (Calls));
            end if;
            if 50.0 in Dyn2 then
               Fail ("FLT-03: 50.0 in Dyn2 was True");
            end if;
         end;
      end;
   end Test_Flt_03;

   -- 20. FLT-04: Universal real / static float with large intermediates
   procedure Test_Flt_04 is
      X : Float := 0.0;
      Y : Long_Float := 0.0;
   begin
      begin
         X := Long_Float'Safe_Large / Long_Float'Safe_Large;
         if X /= 1.0 then
            Fail ("FLT-04: Safe_Large ratio /= 1.0");
         end if;
      exception
         when Constraint_Error =>
            Fail ("FLT-04: Safe_Large ratio raised CE");
      end;

      begin
         X := 1.0E400 * 1.0E-400;
         if X /= 1.0 then
            Fail ("FLT-04: 1E400*1E-400 (F32) /= 1.0");
         end if;
      exception
         when Constraint_Error =>
            Fail ("FLT-04: 1E400*1E-400 (F32) raised CE");
      end;

      begin
         Y := 1.0E400 * 1.0E-400;
         if Y /= 1.0 then
            Fail ("FLT-04: 1E400*1E-400 (F64) /= 1.0");
         end if;
      exception
         when Constraint_Error =>
            Fail ("FLT-04: 1E400*1E-400 (F64) raised CE");
      end;

      begin
         declare
            type F2 is digits 5 range 0.0 .. (Float'Last * 2.0) / 2.0;
         begin
            if Float (F2'Last) /= Float'Last then
               Fail ("FLT-04: F2'Last /= Float'Last");
            end if;
         end;
      exception
         when Constraint_Error =>
            Fail ("FLT-04: static F2 range raised CE");
      end;
   end Test_Flt_04;

   -- 21. FLT-05: Long_Float -> constrained Float subtype rounds before check
   procedure Test_Flt_05 is
      subtype Unit_F is Float range 0.0 .. 0.7;
      subtype Lo_F is Float range 0.1 .. 1.0;
      U : Unit_F := 0.5;
      L : Lo_F := 0.5;
      function Id (X : Long_Float) return Long_Float is
      begin
         return X;
      end Id;
   begin
      begin
         U := Float (Id (0.7));
         U := Unit_F (Id (0.7));
      exception
         when Constraint_Error =>
            Fail ("FLT-05: Unit_F(0.7) raised CE");
      end;

      begin
         L := Float (Id (0.1));
         L := Lo_F (Id (0.1));
      exception
         when Constraint_Error =>
            Fail ("FLT-05: Lo_F(0.1) raised CE");
      end;

      if U <= 0.0 or else L <= 0.0 then
         Fail ("FLT-05: unexpected value");
      end if;
   end Test_Flt_05;

   -- 22. FLT-06: Generic formal float preserves local dynamic subtype bounds
   procedure Test_Flt_06 is
      A : Float := -2.0;
      B : Float := 2.0;
      subtype Dyn is Float digits 3 range A .. B;
      generic
         type F is digits <>;
      package G is
         function Get_First return F;
         function Get_Last return F;
      end G;

      package body G is
         function Get_First return F is
         begin
            return F'First;
         end Get_First;
         function Get_Last return F is
         begin
            return F'Last;
         end Get_Last;
      end G;

      package Inst is new G (Dyn);
   begin
      A := -99.0;
      B := 99.0;
      if Float (Inst.Get_First) /= -2.0 or else Float (Inst.Get_Last) /= 2.0 then
         Fail ("FLT-06: generic dynamic float bounds not frozen");
      end if;
   end Test_Flt_06;

   -- 23. FLT-07: Static null-range float subtype with overflowing bounds
   procedure Test_Flt_07 is
      Raised : Boolean := False;
   begin
      begin
         declare
            subtype Bad_Null is Float range 1.0E40 .. -1.0E40;
         begin
            if 0.0 in Bad_Null then
               null;
            end if;
         end;
      exception
         when Constraint_Error | Numeric_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("FLT-07: Bad_Null did not raise at elaboration");
      end if;
   end Test_Flt_07;

   -- 24. FIX-01: Fixed-to-Integer halfway-away-from-zero with non-pow2 'Small
   procedure Test_Fix_01 is
      type F98 is delta 1.0 / 98.0 range -10.0 .. 10.0;
      for F98'Small use 1.0 / 98.0;
      X  : F98 := 49 * F98'Small;
      NX : F98 := -49 * F98'Small;
   begin
      if Integer (X) /= 1 then
         Fail ("FIX-01: Integer(0.5) =" & Integer'Image (Integer (X)));
      end if;
      if Integer (NX) /= -1 then
         Fail ("FIX-01: Integer(-0.5) =" & Integer'Image (Integer (NX)));
      end if;
   end Test_Fix_01;

   -- 25. FIX-02: 64-bit Fixed/Integer exact conversions above 53 bits
   procedure Test_Fix_02 is
      type Big1 is delta 2.0 ** (-30) range -2.0 ** 30 .. 2.0 ** 30;
      type Big2 is delta 2.0 ** (-29) range -2.0 ** 30 .. 2.0 ** 30;
      type BigI is delta 1.0 range -2.0 ** 60 .. 2.0 ** 60;
      B1 : Big1 := Big1 (67108864.0) + Big1 (Big2'Small);
      B2 : Big2 := Big2 (B1);
      L1 : Long_Integer := 36028797018963969;
      BI : BigI := BigI (L1);
   begin
      if Big1 (B2) /= B1 then
         Fail ("FIX-02: Big1(Big2(B1)) /= B1");
      end if;
      if Long_Integer (BI) /= 36028797018963969 then
         Fail ("FIX-02: Long_Integer(BI) ="
               & Long_Integer'Image (Long_Integer (BI)));
      end if;
   end Test_Fix_02;

   -- 26. FIX-03: universal_fixed '*' exact conversions above 53 bits
   procedure Test_Fix_03 is
      type BigA is delta 2.0 ** (-20) range -2.0 ** 40 .. 2.0 ** 40;
      type BigB is delta 2.0 ** (-10) range -2.0 ** 40 .. 2.0 ** 40;
      type T40A is delta 2.0 ** (-40) range -2.0 ** 20 .. 2.0 ** 20;
      type T40B is delta 2.0 ** (-40) range -2.0 ** 20 .. 2.0 ** 20;
      type T15C is delta 2.0 ** (-15) range -2.0 ** 45 .. 2.0 ** 45;
      BA : BigA := BigA (134217729.0);
      BB : BigB := BigB (134217729.0);
      A  : T40A := T40A (1048576.0) - T40A (32 * T40A'Small);
      B  : T40B := T40B (1048576.0);
      C  : T15C := T15C (A * B);
      Ex : T15C := T15C (1099511627776.0) - T15C'Small;
      P  : Long_Integer;
   begin
      P := Long_Integer (BA * BB);
      if P /= 18014398777917441 then
         Fail ("FIX-03: Long_Integer(BA*BB) =" & Long_Integer'Image (P));
      end if;
      if C /= Ex then
         Fail ("FIX-03: T15C(A*B) /= Ex");
      end if;
   end Test_Fix_03;

   -- 27. FIX-04: Long_Integer(F'Safe_Large) for 64-bit fixed with 'Small = 1.0
   procedure Test_Fix_04 is
      type F64_Int is delta 1.0 range -2.0 ** 40 .. 2.0 ** 40;
      LI : Long_Integer := 0;
   begin
      begin
         LI := Long_Integer (F64_Int'Safe_Large);
         if LI /= Long_Integer'Last then
            Fail ("FIX-04: LI =" & Long_Integer'Image (LI));
         end if;
      exception
         when Constraint_Error =>
            Fail ("FIX-04: Long_Integer(Safe_Large) raised CE");
      end;
   end Test_Fix_04;

   -- 28. FIX-05: Generic formal T'Mantissa and T'Large on non-model bounds
   procedure Test_Fix_05 is
      type F_Edge is delta 0.0625 range -0.126 .. 0.126;
      GM : Integer := 0;
      GL : Long_Float := 0.0;
      generic
         type T is delta <>;
      procedure Check_Gen (M : out Integer; L : out Long_Float);

      procedure Check_Gen (M : out Integer; L : out Long_Float) is
      begin
         M := T'Mantissa;
         L := Long_Float (T'Large);
      end Check_Gen;

      procedure Check_Edge is new Check_Gen (F_Edge);
   begin
      if F_Edge'Mantissa /= 2 or else Long_Float (F_Edge'Large) /= 0.1875 then
         Fail ("FIX-05: direct Mantissa/Large wrong");
      end if;
      Check_Edge (GM, GL);
      if GM /= 2 or else GL /= 0.1875 then
         Fail ("FIX-05: generic Mantissa=" & Integer'Image (GM));
      end if;
   end Test_Fix_05;

   -- 29. FIX-06: Generic formal T'Aft when delta < 0.1 has large denominator
   procedure Test_Fix_06 is
      type T_Aft20 is delta 0.09999999999999999999 range -1.0 .. 1.0;
      generic
         type T is delta <>;
      function Get_Aft return Integer;

      function Get_Aft return Integer is
      begin
         return T'Aft;
      end Get_Aft;

      function Get_Aft20 is new Get_Aft (T_Aft20);
   begin
      if T_Aft20'Aft /= 2 then
         Fail ("FIX-06: direct Aft =" & Integer'Image (T_Aft20'Aft));
      end if;
      if Get_Aft20 /= 2 then
         Fail ("FIX-06: generic Aft =" & Integer'Image (Get_Aft20));
      end if;
   end Test_Fix_06;

   -- 30. FIX-07: Static vs generic 'Fore when bounds round across power of 10
   procedure Test_Fix_07 is
      type F_Up is delta 0.5 range -9.8 .. 9.8;
      GF : Integer := 0;
      GL : Long_Float := 0.0;
      generic
         type T is delta <>;
      procedure Get_Fore_Last (Fo : out Integer; La : out Long_Float);

      procedure Get_Fore_Last (Fo : out Integer; La : out Long_Float) is
      begin
         Fo := T'Fore;
         La := Long_Float (T'Last);
      end Get_Fore_Last;

      procedure Get_Up is new Get_Fore_Last (F_Up);
   begin
      if F_Up'Fore /= 3 or else Long_Float (F_Up'Last) /= 10.0 then
         Fail ("FIX-07: direct Fore=" & Integer'Image (F_Up'Fore));
      end if;
      Get_Up (GF, GL);
      if GF /= 3 or else GL /= 10.0 then
         Fail ("FIX-07: generic Fore=" & Integer'Image (GF));
      end if;
   end Test_Fix_07;

begin
   Test_Lex_001;
   Test_Lex_003;
   Test_Adv_03_01;
   Test_Adv_03_02;
   Test_Adv_03_03;
   Test_Adv_03_04;
   Test_Adv_03_05;
   Test_Adv_03_06;
   Test_Adv_03_07;
   Test_Adv_3_4_01;
   Test_Adv_3_3_02;
   Test_Adv_3_3_03;
   Test_Adv_3_4_04;
   Test_Val_Univ_Ovf;
   Test_Conv_Univ_Ovf;
   Test_Pos_Univ_Clamp;
   Test_Flt_01;
   Test_Flt_02;
   Test_Flt_03;
   Test_Flt_04;
   Test_Flt_05;
   Test_Flt_06;
   Test_Flt_07;
   Test_Fix_01;
   Test_Fix_02;
   Test_Fix_03;
   Test_Fix_04;
   Test_Fix_05;
   Test_Fix_06;
   Test_Fix_07;

   if Failed then
      raise Program_Error;
   else
      Put_Line ("ADV_34_OK");
   end if;
end Adv34_Ch02_03_Decls_Scalars;
