-- Adversarial Regression Suite 35: Chapters 3 & 4 (Composites, Elab, Exprs)
-- Covers all 26 bugs from reg_groups/35_ch03_04.txt:
--   036-01, 036-02, 036-03, 036-05,
--   03_7-01, 03_7-02, 03_7-04,
--   03_8-BUG-01, 03_8-BUG-02, 03_8-BUG-03, 03_8-BUG-06,
--   03_9_elab_01, 03_9_elab_02, 03_9_elab_03, 03_9_elab_05,
--   ADV-04_1-002, ADV-04_1-003,
--   AGG-01, AGG-02,
--   OPS-01, OPS-02, OPS-03,
--   04_6_9-001, 04_6_9-002, 04_6_9-003, 04_6_9-004

-- Library units for 03_9_elab_01
package Adv35_P12a is
   package Inner is
      generic
      function G return Integer;
      task type T is
         entry E (V : out Integer);
      end T;
   end Inner;
end Adv35_P12a;

package body Adv35_P12a is
   package body Inner is separate;
end Adv35_P12a;

separate (Adv35_P12a)
package body Inner is
   function G return Integer is
   begin
      return 22;
   end G;
   task body T is
   begin
      accept E (V : out Integer) do
         V := 33;
      end E;
   end T;
end Inner;

-- Library units for 03_9_elab_02 (ABE checks inside separate subunit)
procedure Adv35_Elab02 (Ok_Subp, Ok_Gen, Ok_Task : out Boolean) is
   procedure Sub (S, G, T : out Boolean) is separate;
begin
   Sub (Ok_Subp, Ok_Gen, Ok_Task);
end Adv35_Elab02;

separate (Adv35_Elab02)
procedure Sub (S, G, T : out Boolean) is
   procedure T1 is
      function F return Integer;
      X : Integer := F;
      function F return Integer is
      begin
         return 1;
      end F;
   begin
      if X = 1 then
         null;
      end if;
   end T1;

   procedure T2 is
      generic
      function Gf return Integer;
      function I is new Gf;
      function Gf return Integer is
      begin
         return 2;
      end Gf;
   begin
      if I = 2 then
         null;
      end if;
   end T2;

   procedure T3 is
      task type Tk;
      type A is access Tk;
      P : A := new Tk;
      task body Tk is
      begin
         null;
      end Tk;
   begin
      if P = null then
         null;
      end if;
   end T3;
begin
   S := False;
   begin
      T1;
   exception
      when Program_Error =>
         S := True;
   end;

   G := False;
   begin
      T2;
   exception
      when Program_Error =>
         G := True;
   end;

   T := False;
   begin
      T3;
   exception
      when Program_Error =>
         T := True;
   end;
end Sub;

-- Library units for 03_9_elab_03 (ABE on library subprogram before body elab)
function Adv35_F03 return Integer;

with Adv35_F03;
package Adv35_Q03 is
   Caught : Boolean := False;
   Val    : Integer := 0;
end Adv35_Q03;

package body Adv35_Q03 is
begin
   Val := Adv35_F03;
exception
   when Program_Error =>
      Caught := True;
end Adv35_Q03;

with Adv35_Q03;
pragma Elaborate (Adv35_Q03);
function Adv35_F03 return Integer is
begin
   return 99;
end Adv35_F03;

-- Library units for 03_9_elab_05 (recursive proc with separate body stub)
package Adv35_Elab05_State is
   My_Err : exception;
   Count  : Integer := 0;
   function Trigger return Integer;
end Adv35_Elab05_State;

package body Adv35_Elab05_State is
   function Trigger return Integer is
   begin
      Count := Count + 1;
      if Count = 2 then
         raise My_Err;
      end if;
      return 0;
   end Trigger;
end Adv35_Elab05_State;

with Adv35_Elab05_State;
procedure Adv35_Elab05_Rec (Result : out Integer) is
   function Pure_Fn return Integer;
   Dummy_V : Integer := Adv35_Elab05_State.Trigger;
   procedure Sep_Sub is separate;
   function Pure_Fn return Integer is
   begin
      return 123;
   end Pure_Fn;
begin
   Result := 0;
   if Adv35_Elab05_State.Count = 1 then
      declare
         Dummy_Res : Integer := 0;
      begin
         Adv35_Elab05_Rec (Dummy_Res);
      exception
         when Adv35_Elab05_State.My_Err =>
            null;
      end;
      Result := Pure_Fn;
   end if;
end Adv35_Elab05_Rec;

separate (Adv35_Elab05_Rec)
procedure Sep_Sub is
begin
   null;
end Sep_Sub;

with Text_IO; use Text_IO;
with Adv35_P12a, Adv35_Elab02, Adv35_Q03, Adv35_F03, Adv35_Elab05_Rec;

procedure Adv35_Ch03_04_Comp_Exprs is

   Failed : Boolean := False;

   procedure Fail (Msg : String) is
   begin
      Put_Line ("FAIL: " & Msg);
      Failed := True;
   end Fail;

   -- 1. 036-01: 9-dimensional array A9'Range(9) and 9D indexing
   procedure Test_036_01 is
      type A9 is array (1 .. 2, 1 .. 2, 1 .. 2, 1 .. 2,
                        1 .. 2, 1 .. 2, 1 .. 2, 1 .. 2,
                        10 .. 20) of Integer;
      Arr : A9;
      Sum : Integer := 0;
   begin
      for I in A9'Range (9) loop
         Sum := Sum + I;
      end loop;
      if Sum /= 165 then
         Fail ("036-01: Sum of A9'Range(9) =" & Integer'Image (Sum));
      end if;
      Arr (1, 2, 1, 2, 1, 2, 1, 2, 15) := 77;
      if Arr (1, 2, 1, 2, 1, 2, 1, 2, 15) /= 77 then
         Fail ("036-01: 9D element readback mismatch");
      end if;
   end Test_036_01;

   -- 2. 036-02: Anonymous array-of-arrays preserves frozen dynamic element bounds
   procedure Test_036_02 is
      type Uncon is array (Integer range <>) of Integer;
      Calls : Integer := 0;
      function Next_Hi return Integer is
      begin
         Calls := Calls + 1;
         return 3 + Calls;
      end Next_Hi;
   begin
      declare
         subtype Row is Uncon (1 .. Next_Hi);
         A, B : array (1 .. 2) of Row;
      begin
         if Calls /= 1 then
            Fail ("036-02: Calls =" & Integer'Image (Calls));
         end if;
         if Row'Last /= 4 or else A (1)'Last /= 4 or else B (1)'Last /= 4 then
            Fail ("036-02: bounds clobbered");
         end if;
      end;
   end Test_036_02;

   -- 3. 036-03: Array component subtype compatibility checked against mark
   procedure Test_036_03 is
      Raised_Con, Raised_Null, Raised_Unc : Boolean := False;
   begin
      begin
         declare
            type T1 is array (1 .. 5) of Positive range 0 .. 5;
         begin
            null;
         end;
      exception
         when Constraint_Error =>
            Raised_Con := True;
      end;

      begin
         declare
            type T2 is array (1 .. 0) of Positive range 0 .. 5;
         begin
            null;
         end;
      exception
         when Constraint_Error =>
            Raised_Null := True;
      end;

      begin
         declare
            type T3 is array (Integer range <>) of Positive range 0 .. 5;
         begin
            null;
         end;
      exception
         when Constraint_Error =>
            Raised_Unc := True;
      end;

      if not (Raised_Con and Raised_Null and Raised_Unc) then
         Fail ("036-03: missed CE on incompatible component subtype");
      end if;
   end Test_036_03;

   -- 4. 036-05: Generic instantiation captures frozen dynamic array bounds
   procedure Test_036_05 is
      generic
         type I1 is (<>);
         type C1 is array (I1) of Integer;
      package G is
         function Len return Integer;
         function Last return I1;
      end G;
      N : Integer := 4;
      subtype Dyn_I is Integer range 2 .. N;
      type C_Dyn is array (Dyn_I) of Integer;

      package body G is
         function Len return Integer is
         begin
            return C1'Length;
         end Len;
         function Last return I1 is
         begin
            return C1'Last;
         end Last;
      end G;

      package Inst is new G (Dyn_I, C_Dyn);
   begin
      N := 99;
      if C_Dyn'Length /= 3 or else Inst.Len /= 3 or else Inst.Last /= 4 then
         Fail ("036-05: generic array bounds not frozen");
      end if;
   end Test_036_05;

   -- 5. 03_7-01: Positional aggregate assigned to discriminant-dependent array
   procedure Test_03_7_01 is
      type Arr is array (Positive range <>) of Integer;
      type Rec (N : Integer := 3) is record
         A : Arr (1 .. N);
      end record;
      R      : Rec (5);
      Raised : Boolean := False;
   begin
      begin
         R.A := (1, 2, 3, 4, 5);
         if R.A (1) /= 1 or else R.A (5) /= 5 then
            Fail ("03_7-01: wrong element values");
         end if;
      exception
         when Constraint_Error =>
            Fail ("03_7-01: positional aggregate raised spurious CE");
      end;

      begin
         R.A := (1, 2, 3);
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("03_7-01: mismatched length missed CE");
      end if;
   end Test_03_7_01;

   -- 6. 03_7-02: Discriminant-constrained access component assignment checks
   procedure Test_03_7_02 is
      type Arr is array (Positive range <>) of Integer;
      type Arr_Ptr is access Arr;
      type Inner (M : Integer := 1) is record
         V : Integer := M;
      end record;
      type Inner_Ptr is access Inner;
      type Outer (N : Integer := 3) is record
         AP : Arr_Ptr (1 .. N);
         IP : Inner_Ptr (M => N);
      end record;
      O      : Outer (N => 4);
      Raised : Boolean;
   begin
      Raised := False;
      begin
         O.AP := new Arr (1 .. 9);
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("03_7-02: O.AP := new Arr(1..9) missed CE");
      end if;

      Raised := False;
      begin
         O.IP := new Inner (M => 9);
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("03_7-02: O.IP := new Inner(9) missed CE");
      end if;

      begin
         O.AP := new Arr (1 .. 4);
         O.IP := new Inner (M => 4);
         if O.AP'Last /= 4 or else O.IP.M /= 4 then
            Fail ("03_7-02: valid assignment bad value");
         end if;
      exception
         when Constraint_Error =>
            Fail ("03_7-02: valid assignment raised CE");
      end;
   end Test_03_7_02;

   -- 7. 03_7-04: Component compatibility check on unconstrained default / agg
   procedure Test_03_7_04 is
      subtype Small is Integer range 1 .. 5;
      type Small_Arr is array (Small range <>) of Integer;
      type Small_Arr_Ptr is access Small_Arr;
      type Inner (M : Small := 1) is record
         V : Integer := M;
      end record;
      type Inner_Ptr is access Inner;
      type Outer_AP (N : Integer := 10) is record
         AP : Small_Arr_Ptr (1 .. N);
      end record;
      type Outer_IP (N : Integer := 10) is record
         IP : Inner_Ptr (M => N);
      end record;
      Raised : Boolean;
   begin
      Raised := False;
      begin
         declare
            O : Outer_AP;
         begin
            if O.N = 10 then
               null;
            end if;
         end;
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("03_7-04: default init Outer_AP missed CE");
      end if;

      Raised := False;
      begin
         declare
            O : Outer_IP := (N => 10, IP => null);
         begin
            if O.N = 10 then
               null;
            end if;
         end;
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("03_7-04: aggregate Outer_IP missed CE");
      end if;
   end Test_03_7_04;

   -- 8. 03_8-BUG-01: Multi-object dynamically constrained access declarations
   procedure Test_03_8_01 is
      type Arr is array (Integer range <>) of Integer;
      type Arr_Ptr is access Arr;
      type Rec (D : Integer) is record
         V : Integer := 0;
      end record;
      type Rec_Ptr is access Rec;
      N : Integer := 0;
      function Next return Integer is
      begin
         N := N + 2;
         return N;
      end Next;
   begin
      declare
         A, B   : Arr_Ptr (1 .. Next);
         X, Y   : Rec_Ptr (Next);
         Raised : Boolean;
      begin
         begin
            A := new Arr'(1 .. 2 => 0);
         exception
            when Constraint_Error =>
               Fail ("03_8-BUG-01: A(1..2) raised CE");
         end;

         Raised := False;
         begin
            A := new Arr'(1 .. 4 => 0);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("03_8-BUG-01: A(1..4) missed CE");
         end if;

         begin
            B := new Arr'(1 .. 4 => 0);
         exception
            when Constraint_Error =>
               Fail ("03_8-BUG-01: B(1..4) raised CE");
         end;

         begin
            X := new Rec'(D => 6, V => 0);
         exception
            when Constraint_Error =>
               Fail ("03_8-BUG-01: X(6) raised CE");
         end;

         Raised := False;
         begin
            X := new Rec'(D => 8, V => 0);
         exception
            when Constraint_Error =>
               Raised := True;
         end;
         if not Raised then
            Fail ("03_8-BUG-01: X(8) missed CE");
         end if;

         begin
            Y := new Rec'(D => 8, V => 0);
         exception
            when Constraint_Error =>
               Fail ("03_8-BUG-01: Y(8) raised CE");
         end;
      end;

      -- Follow-up audit: multi-identifier record components keep distinct frozen constraints
      declare
         C1, C3, C4 : Integer := 0;
         function S_Lo return Integer is begin C1 := C1 + 1; return C1 * 10; end;
         function S_Hi return Integer is begin return C1 * 10 + 5; end;
         function Next_D return Integer is begin C3 := C3 + 1; return C3 + 1; end;
         function Next_Hi return Integer is begin C4 := C4 + 1; return C4 + 1; end;
      begin
         declare
            type R_Multi is record
               S1, S2   : Integer range S_Lo .. S_Hi;
               AR1, AR2 : Rec_Ptr (Next_D);
               AA1, AA2 : Arr_Ptr (1 .. Next_Hi);
            end record;
            XR : R_Multi;
         begin
            begin XR.S1 := 21; Fail ("multi-comp S1 accepted 21"); exception when Constraint_Error => null; end;
            begin XR.S1 := 12; exception when Constraint_Error => Fail ("multi-comp S1 rejected 12"); end;
            begin XR.AR1 := new Rec'(D => 2, V => 0); exception when Constraint_Error => Fail ("multi-comp AR1 rej 2"); end;
            begin XR.AR1 := new Rec'(D => 3, V => 0); Fail ("multi-comp AR1 acc 3"); exception when Constraint_Error => null; end;
            begin XR.AA1 := new Arr (1 .. 2); exception when Constraint_Error => Fail ("multi-comp AA1 rej 2"); end;
            begin XR.AA1 := new Arr (1 .. 3); Fail ("multi-comp AA1 acc 3"); exception when Constraint_Error => null; end;
         end;
      end;
   end Test_03_8_01;

   -- 9. 03_8-BUG-02: Discriminant-dependent constrained access component checks
   procedure Test_03_8_02 is
      type Arr is array (Integer range <>) of Integer;
      type Arr_Ptr is access Arr;
      type Holder (N : Integer) is record
         P : Arr_Ptr (1 .. N);
      end record;
      type Inner (D : Integer) is record
         V : Integer := 0;
      end record;
      type Inner_Ptr is access Inner;
      type Outer (N : Integer) is record
         Q : Inner_Ptr (N);
      end record;
      H      : Holder (3);
      O      : Outer (3);
      Raised : Boolean;

      procedure Mut_Arr (P : in out Arr_Ptr) is
      begin
         P := new Arr'(1 .. 5 => 9);
      end Mut_Arr;
   begin
      Raised := False;
      begin
         H.P := new Arr'(1 .. 5 => 7);
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("03_8-BUG-02: H.P(1..5) missed CE");
      end if;

      Raised := False;
      begin
         O.Q := new Inner'(D => 5, V => 1);
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("03_8-BUG-02: O.Q(5) missed CE");
      end if;

      Raised := False;
      begin
         Mut_Arr (H.P);
      exception
         when Constraint_Error =>
            Raised := True;
      end;
      if not Raised then
         Fail ("03_8-BUG-02: IN OUT copy-back on H.P missed CE");
      end if;
   end Test_03_8_02;

   -- 10. 03_8-BUG-03: Nested subp uses frozen dynamic constraint on access decls
   procedure Test_03_8_03 is
      type Arr is array (Integer range <>) of Integer;
      type Arr_Ptr is access Arr;
      type Rec (D : Integer) is record
         V : Integer := 0;
      end record;
      type Rec_Ptr is access Rec;

      procedure Run is
         M : Integer := 3;
         type Dyn_Int_Ptr is access Integer range 1 .. M;
         subtype Sub_Arr is Arr_Ptr (1 .. M);
         PI : Dyn_Int_Ptr := new Integer'(2);
         PA : Sub_Arr;
         PR : Rec_Ptr (M);

         procedure Inner is
            Raised : Boolean;
         begin
            Raised := False;
            begin
               PI.all := 50;
            exception
               when Constraint_Error =>
                  Raised := True;
            end;
            if not Raised then
               Fail ("03_8-BUG-03: PI.all := 50 missed CE");
            end if;

            begin
               PA := new Arr'(1 .. 3 => 0);
            exception
               when Constraint_Error =>
                  Fail ("03_8-BUG-03: PA(1..3) raised CE");
            end;

            Raised := False;
            begin
               PR := new Rec'(D => 99, V => 0);
            exception
               when Constraint_Error =>
                  Raised := True;
            end;
            if not Raised then
               Fail ("03_8-BUG-03: PR(99) missed CE");
            end if;
         end Inner;
      begin
         M := 99;
         Inner;
      end Run;
   begin
      Run;
   end Test_03_8_03;

   -- 11. 03_8-BUG-06: Incomplete type completed by derived constrained record
   procedure Test_03_8_06 is
      type Rec (D : Integer) is record
         X : Integer := D * 10;
      end record;
      type Inc;
      type Inc_Ptr is access Inc;
      type Inc is new Rec (3);
      P : Inc_Ptr := new Inc;
      V : Inc;
   begin
      if P.D /= 3 or else P.X /= 30 or else V.D /= 3 or else V.X /= 30 then
         Fail ("03_8-BUG-06: bad discriminant or component value");
      end if;
   end Test_03_8_06;

   -- 12. 03_9_elab_01: Generic & task in separate nested package body subunit
   procedure Test_03_9_Elab_01 is
   begin
      begin
         declare
            function Inst is new Adv35_P12a.Inner.G;
         begin
            if Inst /= 22 then
               Fail ("03_9_elab_01: Inst =" & Integer'Image (Inst));
            end if;
         end;
      exception
         when Program_Error =>
            Fail ("03_9_elab_01: spurious Program_Error on generic");
      end;

      begin
         declare
            Obj : Adv35_P12a.Inner.T;
            R   : Integer := 0;
         begin
            Obj.E (R);
            if R /= 33 then
               Fail ("03_9_elab_01: task R =" & Integer'Image (R));
            end if;
         end;
      exception
         when Program_Error =>
            Fail ("03_9_elab_01: spurious Program_Error on task");
      end;
   end Test_03_9_Elab_01;

   -- 13. 03_9_elab_02: ABE checks inside separate subunit
   procedure Test_03_9_Elab_02 is
      Ok_Subp, Ok_Gen, Ok_Task : Boolean := False;
   begin
      Adv35_Elab02 (Ok_Subp, Ok_Gen, Ok_Task);
      if not Ok_Subp then
         Fail ("03_9_elab_02: subprogram ABE missed in subunit");
      end if;
      if not Ok_Gen then
         Fail ("03_9_elab_02: generic ABE missed in subunit");
      end if;
      if not Ok_Task then
         Fail ("03_9_elab_02: task ABE missed in subunit");
      end if;
   end Test_03_9_Elab_02;

   -- 14. 03_9_elab_03: Library subprogram ABE check before body elaboration
   procedure Test_03_9_Elab_03 is
   begin
      if not Adv35_Q03.Caught then
         Fail ("03_9_elab_03: ABE not caught, Val="
               & Integer'Image (Adv35_Q03.Val));
      end if;
      if Adv35_F03 /= 99 then
         Fail ("03_9_elab_03: Adv35_F03 after elab /= 99");
      end if;
   end Test_03_9_Elab_03;

   -- 15. 03_9_elab_05: Recursive proc with separate stub keeps per-call ABE
   procedure Test_03_9_Elab_05 is
      Res : Integer := 0;
   begin
      begin
         Adv35_Elab05_Rec (Res);
         if Res /= 123 then
            Fail ("03_9_elab_05: Res =" & Integer'Image (Res));
         end if;
      exception
         when Program_Error =>
            Fail ("03_9_elab_05: spurious Program_Error after recursion");
      end;
   end Test_03_9_Elab_05;

   -- 16. ADV-04_1-002: 9D array 'Range(9), 'First(9), 'Last(9), 'Length(9), idx
   procedure Test_Adv_04_1_002 is
      type A9 is array (1 .. 2, 1 .. 2, 1 .. 2, 1 .. 2, 1 .. 2,
                        1 .. 2, 1 .. 2, 1 .. 2, 5 .. 9) of Integer;
      X : A9;
      S : Integer := 0;
   begin
      for I in X'Range (9) loop
         S := S + I;
      end loop;
      if S /= 35 then
         Fail ("ADV-04_1-002: X'Range(9) sum =" & Integer'Image (S));
      end if;
      if A9'First (9) /= 5 or else A9'Last (9) /= 9
         or else A9'Length (9) /= 5
      then
         Fail ("ADV-04_1-002: A9 dim-9 attributes wrong");
      end if;
      if X'First (9) /= 5 or else X'Last (9) /= 9
         or else X'Length (9) /= 5
      then
         Fail ("ADV-04_1-002: X dim-9 attributes wrong");
      end if;
      X (1, 1, 1, 1, 1, 1, 1, 1, 5) := 42;
      if X (1, 1, 1, 1, 1, 1, 1, 1, 5) /= 42 then
         Fail ("ADV-04_1-002: X(1,..,5) /= 42");
      end if;
   end Test_Adv_04_1_002;

   -- 17. ADV-04_1-003: 'Size on renaming of bitfield record component
   procedure Test_Adv_04_1_003 is
      subtype Nibble is Integer range 0 .. 15;
      type Rep_Rec is record
         F1 : Boolean;
         F2 : Nibble;
      end record;
      for Rep_Rec use record
         F1 at 0 range 0 .. 0;
         F2 at 0 range 1 .. 4;
      end record;
      RR     : Rep_Rec := (F1 => True, F2 => 9);
      Ren_F2 : Nibble renames RR.F2;
   begin
      if RR.F2'Size /= 4 then
         Fail ("ADV-04_1-003: RR.F2'Size =" & Integer'Image (RR.F2'Size));
      end if;
      if Ren_F2'Size /= 4 then
         Fail ("ADV-04_1-003: Ren_F2'Size =" & Integer'Image (Ren_F2'Size));
      end if;
      if Ren_F2 /= 9 then
         Fail ("ADV-04_1-003: Ren_F2 /= 9");
      end if;
   end Test_Adv_04_1_003;

   -- 18. AGG-01: Sliding 2D aggregates mixing others and named choices
   procedure Test_Agg_01 is
      type UMat is array (Positive range <>, Positive range <>) of Integer;
      subtype CMat is UMat (10 .. 11, 20 .. 22);
      Lo1 : Integer := 10;
      Hi1 : Integer := 11;
      function Ret return CMat is
      begin
         return (1 => (others => 5), 2 => (others => 6));
      end Ret;
   begin
      begin
         declare
            M : CMat := (1 => (others => 5), 2 => (others => 6));
         begin
            if M (10, 20) /= 5 or else M (11, 22) /= 6 then
               Fail ("AGG-01: D1 wrong values");
            end if;
         end;
      exception
         when Constraint_Error =>
            Fail ("AGG-01: D1 raised CE");
      end;

      begin
         declare
            M : CMat := (others => (1 => 7, 2 => 8, 3 => 9));
         begin
            if M (10, 20) /= 7 or else M (11, 22) /= 9 then
               Fail ("AGG-01: D2 wrong values");
            end if;
         end;
      exception
         when Constraint_Error =>
            Fail ("AGG-01: D2 raised CE");
      end;

      begin
         declare
            M : CMat := Ret;
         begin
            if M (10, 21) /= 5 or else M (11, 20) /= 6 then
               Fail ("AGG-01: Ret wrong values");
            end if;
         end;
      exception
         when Constraint_Error =>
            Fail ("AGG-01: Ret raised CE");
      end;

      begin
         declare
            D : UMat (Lo1 .. Hi1, 20 .. 22);
         begin
            D := (1 => (others => 5), 2 => (others => 6));
            if D (10, 22) /= 5 or else D (11, 21) /= 6 then
               Fail ("AGG-01: DYN wrong values");
            end if;
         end;
      exception
         when Constraint_Error =>
            Fail ("AGG-01: DYN raised CE");
      end;
   end Test_Agg_01;

   -- 19. AGG-02: LRM 4.3.2(8) two-step aggregate evaluation order (choices first)
   procedure Test_Agg_02 is
      type UMat is array (Positive range <>, Positive range <>) of Integer;
      Log : String (1 .. 4) := "....";
      Pos : Natural := 0;

      procedure Mark (C : Character) is
      begin
         Pos := Pos + 1;
         Log (Pos) := C;
      end Mark;

      function Ch return Integer is
      begin
         Mark ('C');
         return 1;
      end Ch;

      function Val return Integer is
      begin
         Mark ('V');
         return 10;
      end Val;
   begin
      declare
         M : constant UMat := (1 => (Ch => Val), 2 => (Ch => Val));
      begin
         if Log /= "CCVV" then
            Fail ("AGG-02: eval order Log=" & Log);
         end if;
         if M (1, 1) /= 10 or else M (2, 1) /= 10 then
            Fail ("AGG-02: M element /= 10");
         end if;
      end;
   end Test_Agg_02;

   -- 20. OPS-01: Strict Ada 83 LRM 4.5.3(5) / ACVC C45345C catenation on constrained array
   procedure Test_Ops_01 is
      type C_Str is array (1 .. 4) of Character;
      CS     : C_Str := "abcd";
      R      : C_Str;
      Got_CE : Boolean := False;
   begin
      R := CS (1 .. 2) & CS (3 .. 4);
      if R /= "abcd" then
         Fail ("OPS-01: valid slice catenation wrong result");
      end if;
      begin
         R := CS (3 .. 4) & CS (1 .. 2);
      exception
         when Constraint_Error =>
            Got_CE := True;
      end;
      if not Got_CE then
         Fail ("OPS-01: overflowing constrained slice catenation missed CE");
      end if;
   end Test_Ops_01;

   -- 21. OPS-02: Membership against enclosing dynamic access subtype in nested fn
   procedure Test_Ops_02 is
      type U_Arr is array (Integer range <>) of Integer;
      type U_Acc is access U_Arr;

      procedure Run is
         Lo : Integer := 2;
         Hi : Integer := 5;
         subtype Dyn_UAcc is U_Acc (Lo .. Hi);
         P_Old : U_Acc := new U_Arr'(2 .. 5 => 0);
         P_New : U_Acc := new U_Arr'(10 .. 20 => 0);

         function In_Sub (P : U_Acc) return Boolean is
         begin
            return P in Dyn_UAcc;
         end In_Sub;
      begin
         Lo := 10;
         Hi := 20;
         if not In_Sub (P_Old) then
            Fail ("OPS-02: P_Old not in Dyn_UAcc");
         end if;
         if In_Sub (P_New) then
            Fail ("OPS-02: P_New in Dyn_UAcc");
         end if;
      end Run;
   begin
      Run;
   end Test_Ops_02;

   -- 22. OPS-03: Membership against dynamic subtype inside nested fn in generic
   procedure Test_Ops_03 is
      generic
         type T is range <>;
      procedure Gen_Proc;

      procedure Gen_Proc is
         Lo : T := 2;
         Hi : T := 5;
         subtype Local_Sub is T range Lo .. Hi;

         function Check (V : T) return Boolean is
         begin
            return V in Local_Sub;
         end Check;
      begin
         Lo := 100;
         Hi := 200;
         if not Check (3) then
            Fail ("OPS-03: Check(3) was False");
         end if;
         if Check (150) then
            Fail ("OPS-03: Check(150) was True");
         end if;
      end Gen_Proc;

      procedure Inst is new Gen_Proc (Integer);
   begin
      Inst;
   end Test_Ops_03;

   -- 23. 04_6_9-001: 64-bit Fixed <-> Integer / Fixed / Fixed*Fixed exact >2**53
   procedure Test_04_6_9_001 is
      type Big_Fix is delta 1.0 range -1.0E16 .. 1.0E16;
      type Half_Fix is delta 0.5 range -1.0E16 .. 1.0E16;
      type Qtr_Fix is delta 0.25 range -1.0E16 .. 1.0E16;
      LI : Long_Integer;
      BF : Big_Fix;
      B1 : Big_Fix;
      HF : Half_Fix;
      QF : Qtr_Fix;
      Ex : Qtr_Fix;

      function Id_LI (X : Long_Integer) return Long_Integer is
      begin
         return X;
      end Id_LI;

      function Id_BF (X : Big_Fix) return Big_Fix is
      begin
         return X;
      end Id_BF;
   begin
      LI := Id_LI (9_007_199_254_740_993);
      BF := Big_Fix (LI);
      B1 := Id_BF (100_000_001.0);
      HF := Half_Fix (Big_Fix (Id_LI (4_503_599_627_370_497))) + 0.5;
      QF := Qtr_Fix (HF);
      Ex := Qtr_Fix (Big_Fix (Id_LI (4_503_599_627_370_497))) + 0.5;

      if Long_Integer (BF) /= 9_007_199_254_740_993 then
         Fail ("04_6_9-001: LI->BF->LI lost precision");
      end if;
      if Long_Integer (B1 * B1) /= 10_000_000_200_000_001 then
         Fail ("04_6_9-001: LI(B1*B1) lost precision");
      end if;
      if QF /= Ex then
         Fail ("04_6_9-001: QF /= expected");
      end if;
   end Test_04_6_9_001;

   -- 24. 04_6_9-002: Universal_real multiplying exprs in fixed-point contexts
   procedure Test_04_6_9_002 is
      Third : constant := 1.0 / 3.0;
      type Fix_T is delta 0.25 range -100.0 .. 100.0;
      A : constant Fix_T := 1.0 / 2.0;
      B : constant Fix_T := 3.0 * Third;
      D : Duration := 1.0 / 100.0;
   begin
      if A /= 0.5 or else B /= 1.0 then
         Fail ("04_6_9-002: wrong Fix_T values");
      end if;
      if D <= 0.0 then
         Fail ("04_6_9-002: Duration <= 0.0");
      end if;
      delay 1.0 / 100.0;
   end Test_04_6_9_002;

   -- 25. 04_6_9-003: Large subtype allocator checks discr before storage pool
   procedure Test_04_6_9_003 is
      type Big_Buf is array (1 .. 20_000) of Integer;
      type Big_Rec (D : Integer := 1) is record
         Buf : Big_Buf;
      end record;
      type Acc_Tiny is access Big_Rec (5);
      for Acc_Tiny'Storage_Size use 16;
      type Acc_One is access Big_Rec (5);
      for Acc_One'Storage_Size use 100_000;
      PT     : Acc_Tiny;
      P1     : Acc_One;
      Raised : Boolean;

      function Id (X : Integer) return Integer is
      begin
         return X;
      end Id;
   begin
      Raised := False;
      begin
         PT := new Big_Rec (Id (3));
      exception
         when Constraint_Error =>
            Raised := True;
         when Storage_Error =>
            Fail ("04_6_9-003: TinyPool raised SE instead of CE");
      end;
      if not Raised then
         Fail ("04_6_9-003: TinyPool did not raise CE");
      end if;

      Raised := False;
      begin
         P1 := new Big_Rec (Id (3));
      exception
         when Constraint_Error =>
            Raised := True;
         when Storage_Error =>
            Fail ("04_6_9-003: OnePool bad raised SE instead of CE");
      end;
      if not Raised then
         Fail ("04_6_9-003: OnePool bad did not raise CE");
      end if;

      begin
         P1 := new Big_Rec (5);
         if P1.D /= 5 then
            Fail ("04_6_9-003: OnePool good P1.D /= 5");
         end if;
      exception
         when Storage_Error =>
            Fail ("04_6_9-003: OnePool good raised SE (pool leaked)");
      end;
   end Test_04_6_9_003;

   -- 26. 04_6_9-004: Qualified composite allocator must not stack-allocate huge T
   procedure Test_04_6_9_004 is
      type Huge_Arr is array (1 .. 3_000_000) of Integer;
      type Acc_Huge is access Huge_Arr;
      P    : Acc_Huge;
      Q    : Acc_Huge;
      Cond : Boolean := False;
   begin
      if Cond then
         P := new Huge_Arr'(others => 0);
      end if;
      if P /= null then
         Fail ("04_6_9-004: P unexpectedly non-null");
      end if;
      Q := new Huge_Arr'(others => 42);
      if Q (1) /= 42 or else Q (3_000_000) /= 42 then
         Fail ("04_6_9-004: huge heap alloc values wrong");
      end if;
   end Test_04_6_9_004;

begin
   Test_036_01;
   Test_036_02;
   Test_036_03;
   Test_036_05;
   Test_03_7_01;
   Test_03_7_02;
   Test_03_7_04;
   Test_03_8_01;
   Test_03_8_02;
   Test_03_8_03;
   Test_03_8_06;
   Test_03_9_Elab_01;
   Test_03_9_Elab_02;
   Test_03_9_Elab_03;
   Test_03_9_Elab_05;
   Test_Adv_04_1_002;
   Test_Adv_04_1_003;
   Test_Agg_01;
   Test_Agg_02;
   Test_Ops_01;
   Test_Ops_02;
   Test_Ops_03;
   Test_04_6_9_001;
   Test_04_6_9_002;
   Test_04_6_9_003;
   Test_04_6_9_004;

   if Failed then
      raise Program_Error;
   else
      Put_Line ("ADV_35_OK");
   end if;
end Adv35_Ch03_04_Comp_Exprs;
