-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
-- Adversarial regression tests for Ada 83 Chapters 10-12:
-- Subunits, elaboration pragmas, exceptions, checks, and generics (14 bugs):
--   10_1_2-001, 10_1_2-002, 10_1_2-003, 10_1_2-004, 10_1_2-005,
--   10_3_5_03, EXC-01, EXC-02, EXC-04, ADV-11.5-01,
--   GEN-12-3-01, GEN-12-3-02, GEN-12-3-03, GEN-12-3-05.

-- Shared state for library-level subunit tests
package Adv38_State is
   type Int_Arr3 is array (1 .. 3) of Integer;
   B1_Res     : Integer := 0;
   B2_Count   : Integer := 0;
   B2_N_Log   : Int_Arr3 := (others => 0);
   B2_Loc_Log : Int_Arr3 := (others => 0);
   B4_Was_Con : Boolean := False;
end Adv38_State;

-- ============================================================================
-- [10_1_2-001] Subunit calling parent subprogram's nested subprogram
-- ============================================================================
with Adv38_State;
procedure Adv38_B1_Host (X : Integer) is
   Y : Integer := X + 1;
   function Inner (Z : Integer) return Integer is
   begin
      return X + Y + Z;
   end Inner;
   procedure Sub is separate;
begin
   Sub;
end Adv38_B1_Host;

separate (Adv38_B1_Host)
procedure Sub is
begin
   Adv38_State.B1_Res := Inner (5);
end Sub;

-- ============================================================================
-- [10_1_2-002] Recursive subprogram with local vars and body stub
-- ============================================================================
with Adv38_State;
procedure Adv38_B2_Rec (N : Integer) is
   Loc : Integer := N * 10;
   procedure Check is separate;
begin
   if N > 1 then
      Adv38_B2_Rec (N - 1);
   end if;
   Check;
end Adv38_B2_Rec;

separate (Adv38_B2_Rec)
procedure Check is
begin
   Adv38_State.B2_Count := Adv38_State.B2_Count + 1;
   if Adv38_State.B2_Count in 1 .. 3 then
      Adv38_State.B2_N_Log (Adv38_State.B2_Count) := N;
      Adv38_State.B2_Loc_Log (Adv38_State.B2_Count) := Loc;
   end if;
end Check;

-- ============================================================================
-- [10_1_2-003] Task type body with local vars and body stub (per-instance)
-- ============================================================================
package Adv38_B3_Pkg is
   task type Worker is
      entry Set_Id (Id : Integer);
      entry Report (Res : out Integer);
   end Worker;
end Adv38_B3_Pkg;

package body Adv38_B3_Pkg is
   task body Worker is separate;
end Adv38_B3_Pkg;

separate (Adv38_B3_Pkg)
task body Worker is
   My_Id : Integer := 0;
   function Get_Id return Integer is separate;
begin
   accept Set_Id (Id : Integer) do
      My_Id := Id;
   end Set_Id;
   accept Report (Res : out Integer) do
      Res := Get_Id;
   end Report;
end Worker;

separate (Adv38_B3_Pkg.Worker)
function Get_Id return Integer is
begin
   return My_Id;
end Get_Id;

-- ============================================================================
-- [10_1_2-004] Separate subunit preserves 'Constrained on parent record param
-- ============================================================================
package Adv38_B4_Types is
   type Mut (D : Boolean := False) is record
      case D is
         when False => I : Integer := 0;
         when True  => C : Character := 'Z';
      end case;
   end record;
end Adv38_B4_Types;

with Adv38_B4_Types, Adv38_State;
use Adv38_B4_Types;
procedure Adv38_B4_Host (R : in out Mut) is
   procedure Sub is separate;
begin
   Sub;
end Adv38_B4_Host;

separate (Adv38_B4_Host)
procedure Sub is
begin
   Adv38_State.B4_Was_Con := R'Constrained;
   R := (D => True, C => 'A');
end Sub;

-- ============================================================================
-- [10_1_2-005] Separate package body subunit declaring a task
-- ============================================================================
package Adv38_B5_Pkg is
   function Ask return Integer;
end Adv38_B5_Pkg;

package body Adv38_B5_Pkg is
   package Inner is
      function Ping return Integer;
   end Inner;
   package body Inner is separate;
   function Ask return Integer is
   begin
      return Inner.Ping;
   end Ask;
end Adv38_B5_Pkg;

separate (Adv38_B5_Pkg)
package body Inner is
   task T is
      entry Get (V : out Integer);
   end T;
   task body T is
   begin
      accept Get (V : out Integer) do
         V := 777;
      end Get;
   end T;
   function Ping return Integer is
      R : Integer;
   begin
      T.Get (R);
      return R;
   end Ping;
end Inner;

-- ============================================================================
-- [10_3_5_03] Misplaced pragma Elaborate inside context clause is ignored
-- ============================================================================
package Adv38_Elab_A is
   X : Integer := 0;
end Adv38_Elab_A;

package Adv38_Elab_B is
   Y : Integer := 0;
end Adv38_Elab_B;

with Adv38_Elab_B;
pragma Elaborate (Adv38_Elab_B);
with Text_IO;
package body Adv38_Elab_A is
begin
   X := 1;
end Adv38_Elab_A;

with Adv38_Elab_A;
pragma Elaborate (Adv38_Elab_A);
package body Adv38_Elab_B is
begin
   Y := 2;
end Adv38_Elab_B;

-- ============================================================================
-- [EXC-01] Generic body-local exception identity with enclosing subunit stub
-- ============================================================================
procedure Adv38_Exc01 (Ok : out Boolean) is
   Caught : Boolean := False;

   generic
      with procedure Hook;
   package G is
      procedure Raise_E;
      procedure Run (Got : out Boolean);
   end G;

   procedure Noop;
   procedure Call_P2;

   procedure Sub is separate;

   procedure Noop is
   begin
      null;
   end Noop;

   package body G is
      E : exception;
      procedure Raise_E is
      begin
         raise E;
      end Raise_E;
      procedure Run (Got : out Boolean) is
      begin
         Got := False;
         Hook;
      exception
         when E =>
            Got := True;
      end Run;
   end G;

   package P1 is new G (Hook => Call_P2);
   package P2 is new G (Hook => Noop);

   procedure Call_P2 is
   begin
      P2.Raise_E;
   end Call_P2;
begin
   Ok := False;
   Sub;
   begin
      P1.Run (Caught);
      Ok := False;
   exception
      when others =>
         Ok := not Caught;
   end;
end Adv38_Exc01;

separate (Adv38_Exc01)
procedure Sub is
begin
   null;
end Sub;

-- ============================================================================
-- [EXC-02] Exception in local package body subunit raised by nested subunit
-- ============================================================================
procedure Adv38_Exc02 (Ok : out Boolean) is
   package P is
      procedure Run (Hit : out Boolean);
   end P;
   package body P is separate;
begin
   Ok := False;
   P.Run (Ok);
end Adv38_Exc02;

separate (Adv38_Exc02)
package body P is
   Body_E : exception;
   procedure Deep is separate;
   procedure Run (Hit : out Boolean) is
   begin
      Hit := False;
      Deep;
   exception
      when Body_E =>
         Hit := True;
   end Run;
end P;

separate (Adv38_Exc02.P)
procedure Deep is
begin
   raise Body_E;
end Deep;

-- ============================================================================
-- [GEN-12-3-03] 3-level nested library generic package
-- ============================================================================
generic
   A : Integer;
package Adv38_Gen03_G1 is
   generic
      B : Integer;
   package G2 is
      generic
         C : Integer;
      package G3 is
         function Sum return Integer;
      end G3;
   end G2;
end Adv38_Gen03_G1;

package body Adv38_Gen03_G1 is
   V1 : Integer := A;
   package body G2 is
      V2 : Integer := B;
      package body G3 is
         V3 : Integer := C;
         function Sum return Integer is
         begin
            return V1 * 100 + V2 * 10 + V3;
         end Sum;
      end G3;
   end G2;
end Adv38_Gen03_G1;

-- ============================================================================
-- Main driver for all 14 Ch.10-12 adversarial regressions
-- ============================================================================
with Text_IO; use Text_IO;
with Adv38_State;
with Adv38_B1_Host;
with Adv38_B2_Rec;
with Adv38_B3_Pkg;
with Adv38_B4_Types;
with Adv38_B4_Host;
with Adv38_B5_Pkg;
with Adv38_Elab_A;
with Adv38_Elab_B;
with Adv38_Exc01;
with Adv38_Exc02;
with Adv38_Gen03_G1;

procedure Adv_38_Ch10_12_Subunits_Exc_Gen is
   Failed  : Boolean := False;
   Ok_Flag : Boolean;
   B5_Val  : Integer;

   procedure Fail (Msg : String) is
   begin
      Put_Line ("FAIL: " & Msg);
      Failed := True;
   end Fail;

   -- [10_1_2-003] Task type body with body stub
   procedure Test_10_1_2_003 is
      W1, W2 : Adv38_B3_Pkg.Worker;
      R1, R2 : Integer := 0;
   begin
      W1.Set_Id (111);
      W2.Set_Id (222);
      W1.Report (R1);
      W2.Report (R2);
      if R1 /= 111 or else R2 /= 222 then
         Fail ("10_1_2-003: R1=" & Integer'Image (R1) & " R2=" & Integer'Image (R2));
      end if;
   end Test_10_1_2_003;

   -- [10_1_2-004] Separate subunit preserves 'Constrained on mutable record param
   procedure Test_10_1_2_004 is
      C      : Adv38_B4_Types.Mut (False);
      Got_CE : Boolean := False;
   begin
      Adv38_State.B4_Was_Con := False;
      begin
         Adv38_B4_Host (C);
      exception
         when Constraint_Error =>
            Got_CE := True;
      end;
      if not Adv38_State.B4_Was_Con then
         Fail ("10_1_2-004: R'Constrained was False in subunit");
      end if;
      if not Got_CE then
         Fail ("10_1_2-004: expected Constraint_Error on discriminant change");
      end if;
      if C.D /= False then
         Fail ("10_1_2-004: constrained discriminant was mutated");
      end if;
   end Test_10_1_2_004;

   -- [EXC-04] Chained exception renamings > 32 hops preserve identity
   procedure Test_Exc_04 is
      E0  : exception;
      E1  : exception renames E0;   E2  : exception renames E1;
      E3  : exception renames E2;   E4  : exception renames E3;
      E5  : exception renames E4;   E6  : exception renames E5;
      E7  : exception renames E6;   E8  : exception renames E7;
      E9  : exception renames E8;   E10 : exception renames E9;
      E11 : exception renames E10;  E12 : exception renames E11;
      E13 : exception renames E12;  E14 : exception renames E13;
      E15 : exception renames E14;  E16 : exception renames E15;
      E17 : exception renames E16;  E18 : exception renames E17;
      E19 : exception renames E18;  E20 : exception renames E19;
      E21 : exception renames E20;  E22 : exception renames E21;
      E23 : exception renames E22;  E24 : exception renames E23;
      E25 : exception renames E24;  E26 : exception renames E25;
      E27 : exception renames E26;  E28 : exception renames E27;
      E29 : exception renames E28;  E30 : exception renames E29;
      E31 : exception renames E30;  E32 : exception renames E31;
      E33 : exception renames E32;  E34 : exception renames E33;
      Got_E0  : Boolean := False;
      Got_E34 : Boolean := False;
   begin
      begin
         raise E34;
      exception
         when E0 =>
            Got_E0 := True;
         when others =>
            Got_E0 := False;
      end;
      if not Got_E0 then
         Fail ("EXC-04: E0 did not catch E34");
      end if;

      begin
         raise E0;
      exception
         when E34 =>
            Got_E34 := True;
         when others =>
            Got_E34 := False;
      end;
      if not Got_E34 then
         Fail ("EXC-04: E34 did not catch E0");
      end if;
   end Test_Exc_04;

   -- [ADV-11.5-01] Large array in inner declare block not hoisted to subp entry
   procedure Test_Adv_11_5_01 is
      Caught : Boolean := False;
   begin
      if Integer'Value ("0") = 1 then
         declare
            type Huge is array (1 .. 5_000_000) of Integer;
            A : Huge;
         begin
            A (1) := 1;
         end;
      end if;

      begin
         declare
            type Huge2 is array (1 .. 5_000_000) of Integer;
            B : Huge2;
         begin
            B (1) := 1;
            B (5_000_000) := 2;
         end;
      exception
         when Storage_Error =>
            Caught := True;
      end;

      if not Caught then
         Fail ("ADV-11.5-01: expected Storage_Error from inner declare block");
      end if;
   end Test_Adv_11_5_01;

   -- [GEN-12-3-01] Nested generic in outer spec calls right outer body helper
   procedure Test_Gen_12_3_01 is
      R1, R2 : Integer;

      generic
         V : Integer;
      function Helper return Integer;

      generic
         Val : Integer;
      package Outer is
         generic
            Add : Integer;
         package Inner is
            function Compute return Integer;
         end Inner;
      end Outer;

      function Helper return Integer is
      begin
         return V;
      end Helper;

      package body Outer is
         function H is new Helper (Val);
         package body Inner is
            function Compute return Integer is
            begin
               return H + Add;
            end Compute;
         end Inner;
      end Outer;

      package O1 is new Outer (100);
      package O2 is new Outer (200);
      package I1 is new O1.Inner (1);
      package I2 is new O2.Inner (2);
   begin
      R1 := I1.Compute;
      R2 := I2.Compute;
      if R1 /= 101 or else R2 /= 202 then
         Fail ("GEN-12-3-01: R1=" & Integer'Image (R1) & " R2=" & Integer'Image (R2));
      end if;
   end Test_Gen_12_3_01;

   -- [GEN-12-3-02] 3-level nested generic packages instantiated locally
   procedure Test_Gen_12_3_02 is
      S : Integer;

      generic
         A : Integer;
      package G1 is
         generic
            B : Integer;
         package G2 is
            generic
               C : Integer;
            package G3 is
               function Sum return Integer;
            end G3;
         end G2;
      end G1;

      package body G1 is
         V1 : Integer := A;
         package body G2 is
            V2 : Integer := B;
            package body G3 is
               V3 : Integer := C;
               function Sum return Integer is
               begin
                  return V1 * 100 + V2 * 10 + V3;
               end Sum;
            end G3;
         end G2;
      end G1;

      package I1 is new G1 (1);
      package I2 is new I1.G2 (2);
      package I3 is new I2.G3 (3);
   begin
      S := I3.Sum;
      if S /= 123 then
         Fail ("GEN-12-3-02: Sum=" & Integer'Image (S));
      end if;
   end Test_Gen_12_3_02;

   -- [GEN-12-3-03] 3-level nested library generic package
   procedure Test_Gen_12_3_03 is
      package I1 is new Adv38_Gen03_G1 (1);
      package I2 is new I1.G2 (2);
      package I3 is new I2.G3 (3);
      S : Integer;
   begin
      S := I3.Sum;
      if S /= 123 then
         Fail ("GEN-12-3-03: Sum=" & Integer'Image (S));
      end if;
   end Test_Gen_12_3_03;

   -- [GEN-12-3-05] Program_Error on premature instantiation of nested generic
   procedure Test_Gen_12_3_05 is
      Caught : Boolean := False;

      generic
         Val : Integer;
      package Outer is
         generic
         function Inner return Integer;
      end Outer;

      package body Outer is
         function Try_Early return Integer is
            function E is new Inner;
         begin
            return E;
         end Try_Early;

         package Trigger is
            V : Integer := Try_Early;
         end Trigger;

         function Inner return Integer is
         begin
            return Val;
         end Inner;
      end Outer;
   begin
      begin
         declare
            package O is new Outer (42);
         begin
            null;
         end;
      exception
         when Program_Error =>
            Caught := True;
      end;
      if not Caught then
         Fail ("GEN-12-3-05: expected Program_Error on premature nested generic");
      end if;
   end Test_Gen_12_3_05;

   -- 15. [Audit-B4] 2-level & 3-level nested generics capturing formal IN / IN OUT objects
   procedure Test_Gen_Nested_Formal_Obj is
      generic
         V1 : in out Integer;
         C1 : in Integer;
      package G1 is
         generic
            V2 : in out Integer;
            C2 : in Integer;
         package G2 is
            procedure Bump;
            generic
            package G3 is
               function Read_All return Integer;
               procedure Bump3;
            end G3;
         end G2;
      end G1;

      S1 : Integer := 1;
      S2 : Integer := 10;

      package body G1 is
         package body G2 is
            procedure Bump is
            begin
               V1 := V1 + C1;
               V2 := V2 + C2;
            end Bump;

            package body G3 is
               function Read_All return Integer is
               begin
                  return V1 + V2 + C1 + C2;
               end Read_All;

               procedure Bump3 is
               begin
                  V1 := V1 + 100;
                  V2 := V2 + 1000;
               end Bump3;
            end G3;
         end G2;
      end G1;

      package I1 is new G1 (S1, 5);
      package I2 is new I1.G2 (S2, 20);
      package I3 is new I2.G3;
   begin
      I2.Bump;
      I3.Bump3;
      if S1 /= 106 or else S2 /= 1030 or else I3.Read_All /= 1161 then
         Fail ("Audit-B4: nested generic formal object capture mismatch");
      end if;
   end Test_Gen_Nested_Formal_Obj;

begin
   -- 1. [10_1_2-001]
   Adv38_State.B1_Res := 0;
   Adv38_B1_Host (10);
   if Adv38_State.B1_Res /= 26 then
      Fail ("10_1_2-001: expected 26, got" & Integer'Image (Adv38_State.B1_Res));
   end if;

   -- 2. [10_1_2-002]
   Adv38_State.B2_Count := 0;
   Adv38_B2_Rec (3);
   if Adv38_State.B2_Count /= 3
     or else Adv38_State.B2_N_Log (1) /= 1
     or else Adv38_State.B2_N_Log (2) /= 2
     or else Adv38_State.B2_N_Log (3) /= 3
     or else Adv38_State.B2_Loc_Log (1) /= 10
     or else Adv38_State.B2_Loc_Log (2) /= 20
     or else Adv38_State.B2_Loc_Log (3) /= 30
   then
      Fail ("10_1_2-002: recursive local activation corrupted");
   end if;

   -- 3. [10_1_2-003]
   Test_10_1_2_003;

   -- 4. [10_1_2-004]
   Test_10_1_2_004;

   -- 5. [10_1_2-005]
   B5_Val := Adv38_B5_Pkg.Ask;
   if B5_Val /= 777 then
      Fail ("10_1_2-005: expected 777, got" & Integer'Image (B5_Val));
   end if;

   -- 6. [10_3_5_03]
   if Adv38_Elab_A.X /= 1 or else Adv38_Elab_B.Y /= 2 then
      Fail ("10_3_5_03: unexpected elaboration values");
   end if;

   -- 7. [EXC-01]
   Ok_Flag := False;
   Adv38_Exc01 (Ok_Flag);
   if not Ok_Flag then
      Fail ("EXC-01: generic body-local exception identity lost");
   end if;

   -- 8. [EXC-02]
   Ok_Flag := False;
   Adv38_Exc02 (Ok_Flag);
   if not Ok_Flag then
      Fail ("EXC-02: subunit exception not caught by parent subunit");
   end if;

   -- 9. [EXC-04]
   Test_Exc_04;

   -- 10. [ADV-11.5-01]
   Test_Adv_11_5_01;

   -- 11. [GEN-12-3-01]
   Test_Gen_12_3_01;

   -- 12. [GEN-12-3-02]
   Test_Gen_12_3_02;

   -- 13. [GEN-12-3-03]
   Test_Gen_12_3_03;

   -- 14. [GEN-12-3-05]
   Test_Gen_12_3_05;

   -- 15. [Audit-B4]
   Test_Gen_Nested_Formal_Obj;

   if Failed then
      raise Program_Error;
   else
      Put_Line ("ADV_38_OK");
   end if;
end Adv_38_Ch10_12_Subunits_Exc_Gen;
