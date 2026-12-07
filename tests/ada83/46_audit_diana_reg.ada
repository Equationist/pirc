-- W1_DIANA Regression Test 46: Positive semantics for Ada 83 DIANA semphase fixes.
-- Covers:
--   A83-01-06 (unconstrained subtype before 'Small + constrained subtype after 'Small)
--   A83-02-09 (legal .all dereference after full type declaration)
--   A83-03-06 (fixed-point range membership with universal_real * / bounds)
--   A83-04-01 (qualified unique operator 'Address)
--   A83-05-04 (positional-with-others aggregate assignment to static slice)
--   A83-06-07 (multi-CU single-file library package limited private implicit "/=")
--   A83-10-05 (constrained derived type of formal discrete type with enum & integer actuals)
--   A83-10-08 (legal unconstrained String actual for formal private type)
--   A83-13-06 (valid record 'Size on discriminated variant record)
--   A83-13-08 (valid 'Constrained on private type mark and discriminated object)
--   A83-13-09 (valid null-range choice with in-base-range bounds in case & variant)
--   A83-13-10 (valid placement of Pack, Controlled, Shared, Priority, Suppress)

with System;
package P46_Lim is
   type LP is limited private;
   procedure Init (X : out LP; V : Integer);
   function "=" (L, R : LP) return Boolean;
   type Color_Op is (Red, Green, Blue);
   function "abs" (X : Color_Op) return Color_Op;
   pragma Suppress (Range_Check);
private
   type LP is record
      V : Integer := 0;
   end record;
end P46_Lim;

package body P46_Lim is
   procedure Init (X : out LP; V : Integer) is
   begin
      X.V := V;
   end Init;

   function "=" (L, R : LP) return Boolean is
   begin
      return L.V = R.V;
   end "=";

   function "abs" (X : Color_Op) return Color_Op is
   begin
      return X;
   end "abs";
end P46_Lim;

with Text_IO, System, P46_Lim;
use Text_IO, System, P46_Lim;
procedure Test_46_Audit_Diana is
   pragma Priority (3);
   pragma Suppress (Index_Check);

   -- A83-01-06 positive: unconstrained subtype before 'Small, constrained after 'Small
   type Dec1 is delta 0.1 range -1000.0 .. 1000.0;
   subtype Uncon_Sub is Dec1;
   for Dec1'Small use 0.1;
   subtype Post_Sub is Dec1 range -10.0 .. 10.0;

   -- A83-02-09 positive: legal .all dereference after full declaration
   type Node;
   type Node_Ptr is access Node;
   type Node is record
      V : Integer := 42;
   end record;

   -- A83-03-06: fixed-point range membership with universal_real * / bounds
   type Fix is delta 0.125 range -100.0 .. 100.0;

   -- A83-05-04: positional-with-others aggregate assignment to static slice
   type Int_Arr is array (Integer range <>) of Integer;
   subtype Mid_Idx is Integer range 3 .. 5;

   -- A83-10-05: constrained derived type from formal discrete type
   type Color is (Red, Green, Blue, Yellow);
   subtype Small_Int is Integer range 10 .. 20;
   generic
      type T is (<>);
   package Gen_Der is
      type D is new T range T'First .. T'Last;
      function Next_Of (X : D) return D;
      function Is_First (X : D) return Boolean;
      function Show (X : D) return String;
   end Gen_Der;

   -- A83-10-08 positive: unconstrained String actual in legal contexts (qualified allocator, params)
   generic
      type T is private;
   package Gen_Uncon_Ok is
      type Acc is access T;
      function Check_Eq (X, Y : T) return Boolean;
   end Gen_Uncon_Ok;

   -- A83-13-06 & A83-13-09 positive: valid 'Size + null-range choice in variant part
   type Small_D is range 1 .. 10;
   type Var_Rec (D : Small_D := 1) is record
      case D is
         when 15 .. 12 => null;
         when 1 .. 5   => A : Integer := 11;
         when others   => B : Integer := 22;
      end case;
   end record;
   for Var_Rec'Size use 128;

   -- A83-13-10 positive: legal Pack, Controlled, Shared, Priority in task spec;
   -- invalid pragma Pack (post-forcing occurrence / wrong region) ignored per RM83 2.8(7).
   type Flag_Arr is array (1 .. 8) of Boolean;
   pragma Pack (Flag_Arr);
   type Unpacked_After_Force is array (1 .. 8) of Boolean;
   UAF_Obj : Unpacked_After_Force := (others => False);
   pragma Pack (Unpacked_After_Force);
   package Pack_Body_Ign is
      type Spec_Arr is array (1 .. 8) of Boolean;
      procedure Touch;
   end Pack_Body_Ign;
   type Int_Acc is access Integer;
   pragma Controlled (Int_Acc);
   Shared_Val : Integer := 0;
   pragma Shared (Shared_Val);

   task type Worker is
      pragma Priority (4);
      entry Ping (X : out Integer);
   end Worker;

   L1, L2 : LP;
   FX     : Fix := 5.0;
   Arr    : Int_Arr (1 .. 6) := (1, 2, 3, 4, 5, 6);
   NP     : Node_Ptr := new Node'(V => 99);
   VR     : Var_Rec (D => 3);
   SD     : Small_D := 3;
   Hit    : Integer := 0;
   Op_Adr : System.Address;
   W      : Worker;
   W_Out  : Integer := 0;
   Flags  : Flag_Arr := (True, others => False);

   package body Pack_Body_Ign is
      pragma Pack (Spec_Arr);
      procedure Touch is
      begin
         null;
      end Touch;
   end Pack_Body_Ign;

   package body Gen_Der is
      function Next_Of (X : D) return D is
      begin
         return D'Succ (X);
      end Next_Of;

      function Is_First (X : D) return Boolean is
      begin
         return X = D'First;
      end Is_First;

      function Show (X : D) return String is
      begin
         return D'Image (X);
      end Show;
   end Gen_Der;

   package body Gen_Uncon_Ok is
      function Check_Eq (X, Y : T) return Boolean is
         P : Acc := null;
      begin
         if False and then (Acc'(new T'(X)) /= null) then
            return False;
         end if;
         return P = null and then X = Y;
      end Check_Eq;
   end Gen_Uncon_Ok;

   task body Worker is
   begin
      accept Ping (X : out Integer) do
         X := 77;
      end Ping;
   end Worker;

   package PC is new Gen_Der (Color);
   package PI is new Gen_Der (Small_Int);
   package PS is new Gen_Uncon_Ok (String);
begin
   -- A83-01-06 positive
   if Float (Uncon_Sub'Small) /= 0.1
      or else Float (Post_Sub'Small) /= 0.1
      or else Post_Sub'Mantissa /= 7
   then
      Put_Line ("FAIL A83-01-06");
      raise Program_Error;
   end if;

   -- A83-02-09 positive
   if NP.all.V /= 99 or else NP.all'Size <= 0 then
      Put_Line ("FAIL A83-02-09");
      raise Program_Error;
   end if;

   -- A83-03-06
   if not (FX in 1.0 / 2.0 .. 21.0 / 2.0)
      or else not (FX in 1.0 / 2.0 .. 10.5)
      or else not (FX in 2.0 * 2.0 .. 3.0 * 3.0)
      or else (FX in 1.0 / 4.0 .. 3.0 / 2.0)
   then
      Put_Line ("FAIL A83-03-06");
      raise Program_Error;
   end if;

   -- A83-04-01 positive: qualified unique operator 'Address
   Op_Adr := P46_Lim."abs"'Address;
   if Op_Adr /= P46_Lim."abs"'Address then
      Put_Line ("FAIL A83-04-01");
      raise Program_Error;
   end if;

   -- A83-05-04
   Arr (2 .. 5) := (10, 20, others => 30);
   if Arr /= (1, 10, 20, 30, 30, 6) then
      Put_Line ("FAIL A83-05-04a");
      raise Program_Error;
   end if;
   Arr (Mid_Idx) := (7, others => 9);
   if Arr /= (1, 10, 7, 9, 9, 6) then
      Put_Line ("FAIL A83-05-04b");
      raise Program_Error;
   end if;

   -- A83-06-07: implicit "/=" from library package in same file
   Init (L1, 10);
   Init (L2, 20);
   if not (L1 /= L2) or else not P46_Lim."/=" (L1, L2) then
      Put_Line ("FAIL A83-06-07");
      raise Program_Error;
   end if;

   -- A83-10-05
   Put_Line ("C=" & PC.Show (PC.Next_Of (PC.D'First)) & " F=" & Boolean'Image (PC.Is_First (PC.D'First)));
   Put_Line ("I=" & PI.Show (PI.Next_Of (PI.D'First)) & " F=" & Boolean'Image (PI.Is_First (PI.D'First)));

   -- A83-10-08 positive
   if not PS.Check_Eq ("ab", "ab") or else PS.Check_Eq ("ab", "cd") then
      Put_Line ("FAIL A83-10-08");
      raise Program_Error;
   end if;

   -- A83-13-06, A83-13-08, A83-13-09 positive
   if not P46_Lim.LP'Constrained or else not VR'Constrained or else VR.A /= 11 then
      Put_Line ("FAIL A83-13-08");
      raise Program_Error;
   end if;
   case SD is
      when 15 .. 12 => Hit := 1;
      when 1 .. 5   => Hit := 2;
      when others   => Hit := 3;
   end case;
   if Hit /= 2 then
      Put_Line ("FAIL A83-13-09");
      raise Program_Error;
   end if;

   -- A83-13-10 positive
   Shared_Val := 5;
   W.Ping (W_Out);
   Pack_Body_Ign.Touch;
   if not Flags (1) or else Flags (2) or else Shared_Val /= 5 or else W_Out /= 77
     or else Flag_Arr'Size /= 8 or else Unpacked_After_Force'Size /= 64
     or else Pack_Body_Ign.Spec_Arr'Size /= 64 or else UAF_Obj (1)
   then
      Put_Line ("FAIL A83-13-10");
      raise Program_Error;
   end if;

   Put_Line ("AUDIT_46_DIANA_OK");
end Test_46_Audit_Diana;
