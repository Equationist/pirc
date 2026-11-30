-- Adversarial Regression Test 36: Ada 83 Ch. 5-8 (Statements, Subprograms, Packages, Visibility)
-- Covers 17 bugs:
--   05_1_2_001, 05_3_4_BUG_02, 05_5_9-B1, 06_1_3-BUG-01, 06_1_3-BUG-02,
--   ADV-06-002, PKG-001, PKG-002, PKG-003, PKG-004, PKG-005, vis-01,
--   ADV-8.5-02, ADV-8.7-03, 08_6_nested_standard_uc_hijack,
--   08_6_nested_standard_seqio_skipped, 08_6_nested_predef_pkg_rtl_hijack

-- Library units for 06_1_3-BUG-01: separate subunit preserves 'Constrained & discriminant check
package P36_0613_B1_Pkg is
   type Rec (D : Integer := 1) is record
      Val : Integer := 0;
   end record;
   procedure Outer (R : in out Rec; Saw_Con, Got_CE : out Boolean);
end P36_0613_B1_Pkg;

package body P36_0613_B1_Pkg is
   procedure Outer (R : in out Rec; Saw_Con, Got_CE : out Boolean) is separate;
end P36_0613_B1_Pkg;

separate (P36_0613_B1_Pkg)
procedure Outer (R : in out Rec; Saw_Con, Got_CE : out Boolean) is
   procedure Child is separate;
begin
   Saw_Con := False;
   Got_CE := False;
   Child;
end Outer;

separate (P36_0613_B1_Pkg.Outer)
procedure Child is
begin
   Saw_Con := R'Constrained;
   begin
      R := (D => 4, Val => 99);
   exception
      when Constraint_Error =>
         Got_CE := True;
   end;
end Child;

-- Library units for 06_1_3-BUG-02: recursive subprogram with separate body stub preserves locals
package P36_0613_B2_Pkg is
   type Int_Pair is array (1 .. 2) of Integer;
   Rec_V     : Int_Pair := (0, 0);
   Rec_Len   : Int_Pair := (0, 0);
   Rec_D1    : Int_Pair := (0, 0);
   Call_Seq  : Integer := 0;
   procedure Outer (Depth : Integer);
end P36_0613_B2_Pkg;

package body P36_0613_B2_Pkg is
   procedure Outer (Depth : Integer) is separate;
end P36_0613_B2_Pkg;

separate (P36_0613_B2_Pkg)
procedure Outer (Depth : Integer) is
   type Arr is array (Integer range <>) of Integer;
   V : Integer := Depth * 10;
   D : Arr (1 .. Depth + 1) := (others => Depth * 100);
   procedure Child is separate;
begin
   if Depth = 1 then
      Outer (2);
      Child;
   else
      V := 999;
      D (1) := 888;
      Child;
   end if;
end Outer;

separate (P36_0613_B2_Pkg.Outer)
procedure Child is
begin
   Call_Seq := Call_Seq * 10 + Depth;
   Rec_V (Depth) := V;
   Rec_Len (Depth) := D'Length;
   Rec_D1 (Depth) := D (1);
end Child;

-- Library units for PKG-002: nested package with separate body inside recursive subprogram
package P36_Pkg002_State is
   type Pair is array (1 .. 2) of Integer;
   Got_X   : Pair := (0, 0);
   Got_Sum : Pair := (0, 0);
end P36_Pkg002_State;

with P36_Pkg002_State;
procedure P36_Pkg002_Rec (N : Integer) is
   package P is
      X : Integer := N;
      function Get return Integer;
   end P;
   package body P is separate;
begin
   if N > 1 then
      P36_Pkg002_Rec (N - 1);
   end if;
   P36_Pkg002_State.Got_X (N) := P.X;
   P36_Pkg002_State.Got_Sum (N) := P.Get;
end P36_Pkg002_Rec;

separate (P36_Pkg002_Rec)
package body P is
   Y : Integer := X * 10;
   function Get return Integer is
   begin
      return X + Y;
   end Get;
end P;

-- Library units for PKG-004: Program_Error calling separate subunit before package body elaboration
package P36_Pkg004_Lib is
   function Get return Integer;
end P36_Pkg004_Lib;

package body P36_Pkg004_Lib is
   Secret : Integer := 42;
   function Get return Integer is separate;
end P36_Pkg004_Lib;

separate (P36_Pkg004_Lib)
function Get return Integer is
begin
   return Secret;
end Get;

with P36_Pkg004_Lib;
package P36_Pkg004_Caller is
   Got_PE : Boolean := False;
   V      : Integer := 0;
end P36_Pkg004_Caller;

package body P36_Pkg004_Caller is
begin
   V := P36_Pkg004_Lib.Get;
exception
   when Program_Error =>
      Got_PE := True;
end P36_Pkg004_Caller;

-- Library units for PKG-005: local subprogram before separate nested package body calls P.Get
procedure P36_Pkg005_Run (Res : out Integer) is
   package P is
      function Get return Integer;
   end P;
   function Helper return Integer is
   begin
      return P.Get;
   end Helper;
   package body P is separate;
begin
   Res := Helper;
end P36_Pkg005_Run;

separate (P36_Pkg005_Run)
package body P is
   function Get return Integer is
   begin
      return 42;
   end Get;
end P;

-- Library units for 08_6_nested_standard_uc_hijack
package P36_Uc_Hijack is
   package Standard is
      generic
         type Source is private;
         type Target is private;
      function Unchecked_Conversion (S : Source) return Target;
   end Standard;
end P36_Uc_Hijack;

package body P36_Uc_Hijack is
   package body Standard is
      function Unchecked_Conversion (S : Source) return Target is
         Dummy : Target;
      begin
         raise Program_Error;
         return Dummy;
      end Unchecked_Conversion;
   end Standard;
end P36_Uc_Hijack;

-- Library units for 08_6_nested_standard_seqio_skipped
package P36_Seqio_Pkg is
   package Standard is
      generic
         type Element_Type is private;
      package Sequential_IO is
         function Magic return Integer;
      end Sequential_IO;
   end Standard;
end P36_Seqio_Pkg;

package body P36_Seqio_Pkg is
   package body Standard is
      package body Sequential_IO is
         function Magic return Integer is
         begin
            return 99;
         end Magic;
      end Sequential_IO;
   end Standard;
end P36_Seqio_Pkg;

-- Library units for 08_6_nested_predef_pkg_rtl_hijack
package P36_Predef_Hijack is
   Called : Boolean := False;
   package Text_IO is
      procedure Put_Line (S : String);
   end Text_IO;
   package Calendar is
      function Clock return Integer;
   end Calendar;
end P36_Predef_Hijack;

package body P36_Predef_Hijack is
   package body Text_IO is
      procedure Put_Line (S : String) is
      begin
         if S'Length > 0 then
            Called := True;
         end if;
      end Put_Line;
   end Text_IO;
   package body Calendar is
      function Clock return Integer is
      begin
         return 4242;
      end Clock;
   end Calendar;
end P36_Predef_Hijack;

with Text_IO; use Text_IO;
with P36_0613_B1_Pkg;
with P36_0613_B2_Pkg;
with P36_Pkg002_State;
with P36_Pkg002_Rec;
with P36_Pkg004_Caller, P36_Pkg004_Lib;
with P36_Pkg005_Run;
with P36_Uc_Hijack;
with P36_Seqio_Pkg;
with P36_Predef_Hijack;

procedure Adv_36_Ch05_08_Stmts_Pkgs_Vis is
   Failed : Boolean := False;

   procedure Fail (Msg : String) is
   begin
      Put_Line ("FAIL: " & Msg);
      Failed := True;
   end Fail;

   -- 1. 05_1_2_001: discriminant-dependent constrained access record components
   procedure Test_05_1_2_001 is
      type Int_Arr is array (Positive range <>) of Integer;
      type Arr_Ptr is access Int_Arr;
      type Rec (D : Natural := 2) is record
         A : Int_Arr (1 .. D) := (others => 1);
      end record;
      type Rec_Ptr is access Rec;
      type Outer (K : Natural := 2) is record
         RP : Rec_Ptr (K);
         AP : Arr_Ptr (1 .. K);
      end record;
      O : Outer (K => 2);
      Got_RP_CE : Boolean := False;
      Got_AP_CE : Boolean := False;
   begin
      begin
         O.RP := new Rec'(D => 5, A => (1 .. 5 => 9));
         Fail ("05_1_2_001: O.RP missed Constraint_Error");
      exception
         when Constraint_Error =>
            Got_RP_CE := True;
      end;
      if not Got_RP_CE or else O.RP /= null then
         Fail ("05_1_2_001: O.RP not null or no CE");
      end if;

      begin
         O.AP := new Int_Arr'(1 .. 5 => 9);
         Fail ("05_1_2_001: O.AP missed Constraint_Error");
      exception
         when Constraint_Error =>
            Got_AP_CE := True;
      end;
      if not Got_AP_CE or else O.AP /= null then
         Fail ("05_1_2_001: O.AP not null or no CE");
      end if;

      -- Valid assignments with matching discriminant/bounds
      O.RP := new Rec'(D => 2, A => (1 .. 2 => 7));
      O.AP := new Int_Arr'(1 .. 2 => 8);
      if O.RP.D /= 2 or else O.RP.A (2) /= 7 or else O.AP (1) /= 8 then
         Fail ("05_1_2_001: valid constrained access assign mismatch");
      end if;
   end Test_05_1_2_001;

   -- 2. 05_3_4_BUG_02: selected/indexed components of function results in case
   procedure Test_05_3_4_Bug02 is
      subtype Small is Integer range 1 .. 5;
      type Rec is record
         C : Small;
      end record;
      type S_Arr is array (1 .. 2) of Small;
      Hit_Rec : Integer := 0;
      Hit_Arr : Integer := 0;

      function Make return Rec is
      begin
         return (C => 3);
      end Make;

      function Make_Arr return S_Arr is
      begin
         return (4, 5);
      end Make_Arr;
   begin
      case Make.C is
         when 1 .. 5 => Hit_Rec := 1;
         when 99     => Hit_Rec := 2;
         when others => Hit_Rec := 3;
      end case;

      case Make_Arr (1) is
         when 1 .. 5 => Hit_Arr := 1;
         when 99     => Hit_Arr := 2;
         when others => Hit_Arr := 3;
      end case;

      if Hit_Rec /= 1 or else Hit_Arr /= 1 then
         Fail ("05_3_4_BUG_02: wrong case branch taken");
      end if;
   end Test_05_3_4_Bug02;

   -- 3. 05_5_9-B1: unconditional raise in declarative part bypasses inner handler
   procedure Test_05_5_9_B1 is
      My_Exc    : exception;
      Inner_Hit : Boolean := False;
      Outer_Hit : Boolean := False;
   begin
      begin
         declare
            package P is end P;
            package body P is
            begin
               raise My_Exc;
            end P;
         begin
            Inner_Hit := True;
         exception
            when others =>
               Inner_Hit := True;
         end;
      exception
         when My_Exc =>
            Outer_Hit := True;
      end;
      if Inner_Hit or else not Outer_Hit then
         Fail ("05_5_9-B1: declarative exception propagation wrong");
      end if;
   end Test_05_5_9_B1;

   -- 4. 06_1_3-BUG-01: separate subunit preserves 'Constrained and discriminant check
   procedure Test_06_1_3_Bug01 is
      RC      : P36_0613_B1_Pkg.Rec (3) := (D => 3, Val => 10);
      RU      : P36_0613_B1_Pkg.Rec := (D => 2, Val => 5);
      Saw_Con : Boolean := False;
      Got_CE  : Boolean := False;
   begin
      P36_0613_B1_Pkg.Outer (RC, Saw_Con, Got_CE);
      if not Saw_Con or else not Got_CE or else RC.D /= 3 or else RC.Val /= 10 then
         Fail ("06_1_3-BUG-01: constrained actual check failed");
      end if;

      P36_0613_B1_Pkg.Outer (RU, Saw_Con, Got_CE);
      if Saw_Con or else Got_CE or else RU.D /= 4 or else RU.Val /= 99 then
         Fail ("06_1_3-BUG-01: unconstrained actual check failed");
      end if;
   end Test_06_1_3_Bug01;

   -- 5. 06_1_3-BUG-02: recursive subprogram with separate stub preserves locals
   procedure Test_06_1_3_Bug02 is
   begin
      P36_0613_B2_Pkg.Outer (1);
      if P36_0613_B2_Pkg.Call_Seq /= 21 then
         Fail ("06_1_3-BUG-02: unexpected call sequence");
      end if;
      if P36_0613_B2_Pkg.Rec_V (2) /= 999
         or else P36_0613_B2_Pkg.Rec_Len (2) /= 3
         or else P36_0613_B2_Pkg.Rec_D1 (2) /= 888
      then
         Fail ("06_1_3-BUG-02: depth 2 locals corrupted");
      end if;
      if P36_0613_B2_Pkg.Rec_V (1) /= 10
         or else P36_0613_B2_Pkg.Rec_Len (1) /= 2
         or else P36_0613_B2_Pkg.Rec_D1 (1) /= 100
      then
         Fail ("06_1_3-BUG-02: depth 1 locals corrupted");
      end if;
   end Test_06_1_3_Bug02;

   -- 6. ADV-06-002: task entry IN OUT / OUT view conversion on rep-changed record
   procedure Test_Adv_06_002 is
      type Base_R is record
         A, B : Integer;
      end record;
      type Rep_R is new Base_R;
      for Rep_R use record
         B at 0 range 0 .. 31;
         A at 4 range 0 .. 31;
      end record;
      task W is
         entry Mut (R : in out Base_R);
         entry Set (R : out Base_R);
      end W;
      RR : Rep_R := (A => 10, B => 20);
      task body W is
      begin
         accept Mut (R : in out Base_R) do
            R.A := R.A + 100;
            R.B := R.B + 200;
         end Mut;
         accept Set (R : out Base_R) do
            R := (A => 77, B => 88);
         end Set;
      end W;
   begin
      W.Mut (Base_R (RR));
      if RR.A /= 110 or else RR.B /= 220 then
         Fail ("ADV-06-002: Mut view conversion lost updates");
      end if;
      W.Set (Base_R (RR));
      if RR.A /= 77 or else RR.B /= 88 then
         Fail ("ADV-06-002: Set view conversion lost updates");
      end if;
   end Test_Adv_06_002;

   -- 7. PKG-001: task in nested package spec with optional body activated at body begin
   procedure Test_Pkg_001 is
      Activated : Boolean := False;
      task type Worker is
         entry Ping;
      end Worker;
      package Outer is
         package Inner is
            W : Worker;
         end Inner;
      end Outer;
      task body Worker is
      begin
         accept Ping;
      end Worker;
      package body Outer is
         package body Inner is
         begin
            select
               W.Ping;
               Activated := True;
            or
               delay 0.05;
            end select;
         end Inner;
      begin
         if not Activated then
            Outer.Inner.W.Ping;
         end if;
      end Outer;
   begin
      if not Activated then
         Fail ("PKG-001: task in nested pkg spec not activated before body begin");
      end if;
   end Test_Pkg_001;

   -- 8. PKG-002: nested package with separate body inside recursive subprogram
   procedure Test_Pkg_002 is
   begin
      P36_Pkg002_Rec (2);
      if P36_Pkg002_State.Got_X (1) /= 1
         or else P36_Pkg002_State.Got_Sum (1) /= 11
         or else P36_Pkg002_State.Got_X (2) /= 2
         or else P36_Pkg002_State.Got_Sum (2) /= 22
      then
         Fail ("PKG-002: recursive separate package body shared state");
      end if;
   end Test_Pkg_002;

   -- 9. PKG-003: nested pkg body unconditionally raises before enclosing pkg handler
   procedure Test_Pkg_003 is
      E            : exception;
      Caught_Outer : Boolean := False;
      Outer_Stmt   : Boolean := False;
      Outer_Hand   : Boolean := False;
   begin
      begin
         declare
            package Outer is
               V : Integer := 0;
            end Outer;
            package body Outer is
               package Inner is
               end Inner;
               package body Inner is
               begin
                  raise E;
               end Inner;
            begin
               V := 1;
               Outer_Stmt := True;
            exception
               when others =>
                  V := 2;
                  Outer_Hand := True;
            end Outer;
         begin
            null;
         end;
      exception
         when E =>
            Caught_Outer := True;
      end;
      if not Caught_Outer or else Outer_Stmt or else Outer_Hand then
         Fail ("PKG-003: nested package raise mishandled");
      end if;
   end Test_Pkg_003;

   -- 10. PKG-004: Program_Error on calling separate subunit before body elaboration
   procedure Test_Pkg_004 is
   begin
      if not P36_Pkg004_Caller.Got_PE or else P36_Pkg004_Caller.V /= 0 then
         Fail ("PKG-004: missing Program_Error before package body elaboration");
      end if;
      if P36_Pkg004_Lib.Get /= 42 then
         Fail ("PKG-004: call after elaboration returned wrong value");
      end if;
   end Test_Pkg_004;

   -- 11. PKG-005: local subprogram declared before separate package body calls P.Get
   procedure Test_Pkg_005 is
      Res : Integer := 0;
   begin
      P36_Pkg005_Run (Res);
      if Res /= 42 then
         Fail ("PKG-005: expected 42 from Helper -> P.Get");
      end if;
   end Test_Pkg_005;

   -- 12. vis-01: expanded name with enclosing operator-symbol prefix
   procedure Test_Vis_01 is
      type T is new Integer;
      R1, R2 : T;

      package Op_Pkg is
         function "*" (L, R : Integer) return Integer;
      end Op_Pkg;

      function "+" (A, B : T) return T is
         X : T := T (Integer (A) + Integer (B));
      begin
         declare
            X : T := 0;
         begin
            return "+".X;
         end;
      end "+";

      function "*" (A, B : T) return T is
      begin
         declare
            A : T := 0;
            B : T := 0;
         begin
            return T (Integer ("*".A) * Integer ("*".B));
         end;
      end "*";

      package body Op_Pkg is
         function "*" (L, R : Integer) return Integer is
            A_Prod : Integer := Standard."*" (L, R);
         begin
            return Op_Pkg."*".A_Prod;
         end "*";
      end Op_Pkg;
   begin
      R1 := T (10) + T (32);
      R2 := T (6) * T (7);
      if Integer (R1) /= 42 or else Integer (R2) /= 42
         or else Op_Pkg."*" (3, 4) /= 12
      then
         Fail ("vis-01: operator-symbol expanded name returned wrong value");
      end if;
   end Test_Vis_01;

   -- 13. ADV-8.5-02: renaming variant component of constant array/record/IN param
   procedure Test_Adv_8_5_02 is
      type Rec (D : Boolean := True) is record
         case D is
            when True  => X : Integer;
            when False => Y : Float;
         end case;
      end record;
      type Rec_Arr is array (1 .. 2) of Rec;
      type Outer is record
         Inner : Rec;
      end record;
      CA : constant Rec_Arr := (1 .. 2 => (D => True, X => 11));
      CO : constant Outer := (Inner => (D => True, X => 22));
      R1 : Integer renames CA (1).X;
      R2 : Integer renames CO.Inner.X;
      P_OK : Boolean := False;

      procedure Check_In (A : in Rec_Arr) is
         R3 : Integer renames A (2).X;
      begin
         if R3 = 11 then
            P_OK := True;
         end if;
      end Check_In;
   begin
      Check_In (CA);
      if R1 /= 11 or else R2 /= 22 or else not P_OK then
         Fail ("ADV-8.5-02: constant variant component renaming mismatch");
      end if;
   end Test_Adv_8_5_02;

   -- 14. ADV-8.7-03: overloaded function prefix disambiguated by attribute
   procedure Test_Adv_8_7_03 is
      type Rec (D : Boolean := True) is record
         X : Integer := 0;
      end record;
      Sum : Integer := 0;
      function F0 return String;
      function F0 return Integer;
      function F1 (N : Integer) return String;
      function F1 (N : Integer) return Integer;
      function R0 return Rec;
      function R0 return Integer;

      function F0 return String is
      begin
         return "hello";
      end F0;

      function F0 return Integer is
      begin
         return 99;
      end F0;

      function F1 (N : Integer) return String is
      begin
         return "abc";
      end F1;

      function F1 (N : Integer) return Integer is
      begin
         return N;
      end F1;

      function R0 return Rec is
      begin
         return (D => True, X => 1);
      end R0;

      function R0 return Integer is
      begin
         return 2;
      end R0;
   begin
      for I in F0'Range loop
         Sum := Sum + I;
      end loop;
      if F0'Length /= 5
         or else F1 (1)'Length /= 3
         or else not R0'Constrained
         or else Sum /= 15
      then
         Fail ("ADV-8.7-03: attribute prefix overload resolution wrong");
      end if;
   end Test_Adv_8_7_03;

   -- 15. 08_6_nested_standard_uc_hijack
   procedure Test_08_6_Uc_Hijack is
      function F is new P36_Uc_Hijack.Standard.Unchecked_Conversion (Integer, Integer);
      V      : Integer := 0;
      Got_PE : Boolean := False;
   begin
      begin
         V := F (42);
         Fail ("08_6_nested_standard_uc_hijack: intrinsic hijacked user generic");
      exception
         when Program_Error =>
            Got_PE := True;
      end;
      if not Got_PE or else V /= 0 then
         Fail ("08_6_nested_standard_uc_hijack: expected Program_Error");
      end if;
   end Test_08_6_Uc_Hijack;

   -- 16. 08_6_nested_standard_seqio_skipped
   procedure Test_08_6_Seqio_Skipped is
      package S is new P36_Seqio_Pkg.Standard.Sequential_IO (Integer);
   begin
      if S.Magic /= 99 then
         Fail ("08_6_nested_standard_seqio_skipped: Magic /= 99");
      end if;
   end Test_08_6_Seqio_Skipped;

   -- 17. 08_6_nested_predef_pkg_rtl_hijack
   procedure Test_08_6_Predef_Hijack is
   begin
      P36_Predef_Hijack.Text_IO.Put_Line ("SHOULD_NOT_PRINT");
      if not P36_Predef_Hijack.Called then
         Fail ("08_6_nested_predef_pkg_rtl_hijack: user Text_IO hijacked");
      end if;
      if P36_Predef_Hijack.Calendar.Clock /= 4242 then
         Fail ("08_6_nested_predef_pkg_rtl_hijack: user Calendar hijacked");
      end if;
   end Test_08_6_Predef_Hijack;

begin
   Test_05_1_2_001;
   Test_05_3_4_Bug02;
   Test_05_5_9_B1;
   Test_06_1_3_Bug01;
   Test_06_1_3_Bug02;
   Test_Adv_06_002;
   Test_Pkg_001;
   Test_Pkg_002;
   Test_Pkg_003;
   Test_Pkg_004;
   Test_Pkg_005;
   Test_Vis_01;
   Test_Adv_8_5_02;
   Test_Adv_8_7_03;
   Test_08_6_Uc_Hijack;
   Test_08_6_Seqio_Skipped;
   Test_08_6_Predef_Hijack;

   if Failed then
      raise Program_Error;
   else
      Put_Line ("ADV_36_OK");
   end if;
end Adv_36_Ch05_08_Stmts_Pkgs_Vis;
