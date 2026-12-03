-- Strict ISO/IEC 8652:1995 self-verifying regression test (Wave 2)
-- Tests strict Ada 95 requirements where GNAT FSF GCC 14 diverges from the LRM.
with Ada.Finalization;
package Strict_Iso_W2_Ctrl is
   Fin_Hits : Integer := 0;
   Adj_Hits : Integer := 0;
   type Tracked is new Ada.Finalization.Controlled with record
      V : Integer := 0;
   end record;
   procedure Adjust (Obj : in out Tracked);
   procedure Finalize (Obj : in out Tracked);
end Strict_Iso_W2_Ctrl;

package body Strict_Iso_W2_Ctrl is
   procedure Adjust (Obj : in out Tracked) is
   begin
      Adj_Hits := Adj_Hits + 1;
      Obj.V := Obj.V + 1;
   end Adjust;
   procedure Finalize (Obj : in out Tracked) is
   begin
      if Obj.V >= 0 then
         Fin_Hits := Fin_Hits + 1;
      end if;
   end Finalize;
end Strict_Iso_W2_Ctrl;

with Ada.Exceptions;
with Ada.Text_IO; use Ada.Text_IO;
with Strict_Iso_W2_Ctrl;

procedure Strict_Iso_W2 is
   procedure Check (Cond : Boolean; Msg : String) is
   begin
      if not Cond then
         Ada.Exceptions.Raise_Exception (Program_Error'Identity, Msg);
      end if;
   end Check;

   function Ident_F (X : Long_Float) return Long_Float is
   begin
      return X;
   end Ident_F;
begin
   -- 1. RM A.5.3(48): S'Remainder(X, 0.0) must raise Constraint_Error
   -- (GNAT FSF GCC 14 silently returns NaN instead of raising Constraint_Error)
   declare
      Got_CE : Boolean := False;
      Dummy  : Long_Float := 0.0;
   begin
      begin
         Dummy := Long_Float'Remainder (Ident_F (5.0), Ident_F (0.0));
      exception
         when Constraint_Error => Got_CE := True;
      end;
      Check (Got_CE and then Dummy = 0.0, "RM A.5.3(48) Remainder(X, 0.0) -> Constraint_Error");
   end;

   -- 2. RM 3.5(55), 2.4.1: S'Value must reject real literals missing digits on either side of '.'
   -- (GNAT FSF GCC 14 accepts ".5" / "5." without raising Constraint_Error)
   declare
      Bad1 : Boolean := False;
      Bad2 : Boolean := False;
      Tmp  : Long_Float := 0.0;
   begin
      begin
         Tmp := Long_Float'Value (".5");
      exception
         when Constraint_Error => Bad1 := True;
      end;
      begin
         Tmp := Long_Float'Value ("5.");
      exception
         when Constraint_Error => Bad2 := True;
      end;
      Check (Bad1 and then Bad2 and then Tmp = 0.0, "RM 3.5(55) Val_F64 rejects .5 and 5.");
   end;

   -- 3. RM 7.6(17): Controlled self-assignment X := X must run Finalize and Adjust
   -- (GNAT FSF GCC 14 skips self-assignment completely)
   declare
      T  : Strict_Iso_W2_Ctrl.Tracked;
      F0 : Integer;
      A0 : Integer;
   begin
      T.V := 10;
      F0 := Strict_Iso_W2_Ctrl.Fin_Hits;
      A0 := Strict_Iso_W2_Ctrl.Adj_Hits;
      T := T;
      Check (Strict_Iso_W2_Ctrl.Fin_Hits = F0 + 1
             and then Strict_Iso_W2_Ctrl.Adj_Hits = A0 + 1
             and then T.V = 11,
             "RM 7.6(17) controlled self-assignment runs Finalize + Adjust");
   end;

   Put_Line ("STRICT_ISO_W2=PASS");
end Strict_Iso_W2;
