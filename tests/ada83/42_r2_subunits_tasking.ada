-- Round-2 Regression Test 42: Task-Safe Subunits (H20), Recursive Renamings
-- & Task Handles (H21), Local Pkg Separate Body Tasks (H22), Optional Pkg Body
-- with Later Generic Body (H25), Recursive Task Subunit Elab Flag (M10),
-- Subunit Record Renaming 'Constrained (M11), Self-Withing Subunit (M12),
-- and Misplaced Pragma Elaborate (M13).

-- [H20] Concurrent tasks calling subprogram with separate subunit
package R2_Reent is
   task Sync is
      entry T1_In;
      entry Start_T2;
      entry T2_In;
      entry T1_Can_Check;
      entry T1_Done_Check;
      entry T2_Can_Exit;
   end Sync;
   procedure Work (Id : Integer; Res : out Integer);
end R2_Reent;

package body R2_Reent is
   task body Sync is
   begin
      accept T1_In;
      accept Start_T2;
      accept T2_In;
      accept T1_Can_Check;
      accept T1_Done_Check;
      accept T2_Can_Exit;
   end Sync;
   procedure Work (Id : Integer; Res : out Integer) is separate;
end R2_Reent;

separate (R2_Reent)
procedure Work (Id : Integer; Res : out Integer) is
   Local_Val : Integer := Id * 100;
   Tmp       : Integer := 0;
   procedure Check (Obs : out Integer) is separate;
begin
   if Id = 1 then
      Sync.T1_In;
      Sync.T1_Can_Check;
      Check (Tmp);
      Res := Tmp;
      Sync.T1_Done_Check;
   else
      Sync.T2_In;
      Sync.T2_Can_Exit;
      Check (Tmp);
      Res := Tmp;
   end if;
end Work;

separate (R2_Reent.Work)
procedure Check (Obs : out Integer) is
begin
   Obs := Local_Val + Id;
end Check;

-- [H21] Recursive parent saving/restoring renamings across separate subunits
package R2_Rec_Ren is
   type Int_Arr is array (Positive range <>) of Integer;
   procedure Run (Depth : Positive; OK : in out Boolean);
end R2_Rec_Ren;

package body R2_Rec_Ren is
   procedure Run (Depth : Positive; OK : in out Boolean) is separate;
end R2_Rec_Ren;

separate (R2_Rec_Ren)
procedure Run (Depth : Positive; OK : in out Boolean) is
   Loc_Arr : Int_Arr (1 .. Depth + 1) := (others => Depth * 100);
   Ren_El  : Integer renames Loc_Arr (Depth);
   Ren_Sl  : Int_Arr renames Loc_Arr (1 .. Depth);
   procedure Sub is separate;
begin
   Sub;
end Run;

separate (R2_Rec_Ren.Run)
procedure Sub is
begin
   if Depth > 1 then
      Run (Depth - 1, OK);
   end if;
   if Ren_El /= Depth * 100 or Ren_Sl'Length /= Depth then
      OK := False;
   end if;
end Sub;

-- [M10] Recursive task body subunit elab flag restoration on inner abort
package R2_Rec_Task is
   Abort_Inner   : exception;
   False_PE_Task : Boolean := False;
   procedure Run (Depth : Positive);
end R2_Rec_Task;

package body R2_Rec_Task is
   procedure Run (Depth : Positive) is separate;
end R2_Rec_Task;

separate (R2_Rec_Task)
procedure Run (Depth : Positive) is
   task type T is
      entry Ping;
   end T;
   package Trigger is
      procedure Dummy;
   end Trigger;
   package body Trigger is
      procedure Dummy is begin null; end Dummy;
   begin
      if Depth = 2 then raise Abort_Inner; end if;
   end Trigger;
   task body T is separate;
begin
   if Depth = 1 then
      begin
         Run (2);
      exception
         when Abort_Inner => null;
      end;
      begin
         declare
            X : T;
         begin
            X.Ping;
         end;
      exception
         when Program_Error => False_PE_Task := True;
      end;
   end if;
end Run;

separate (R2_Rec_Task.Run)
task body T is
begin
   accept Ping;
end T;

-- [M11] Subunit accessing parent renaming of unconstrained in out record
package R2_Ren_Con is
   type Var_Rec (Len : Natural := 1) is record
      Data : String (1 .. Len);
   end record;
   procedure Check (R : in out Var_Rec; R_C, Ren_C, CE : out Boolean);
end R2_Ren_Con;

package body R2_Ren_Con is
   procedure Check (R : in out Var_Rec; R_C, Ren_C, CE : out Boolean) is separate;
end R2_Ren_Con;

separate (R2_Ren_Con)
procedure Check (R : in out Var_Rec; R_C, Ren_C, CE : out Boolean) is
   Ren_R : Var_Rec renames R;
   procedure Sub is separate;
begin
   Sub;
end Check;

separate (R2_Ren_Con.Check)
procedure Sub is
begin
   R_C   := R'Constrained;
   Ren_C := Ren_R'Constrained;
   CE    := False;
   begin
      Ren_R := (Len => 3, Data => "XYZ");
   exception
      when Constraint_Error => CE := True;
   end;
end Sub;

-- [H25] Optional library package body instantiating generic whose body is later
generic
   K : Integer;
package R2_Gen_H25 is
   function Val return Integer;
end R2_Gen_H25;

package R2_Opt_Q is
   Res : Integer := 0;
end R2_Opt_Q;

with R2_Gen_H25;
package body R2_Opt_Q is
begin
   declare
      package I is new R2_Gen_H25 (5);
   begin
      Res := I.Val;
   end;
end R2_Opt_Q;

package body R2_Gen_H25 is
   function Val return Integer is
   begin
      return K + 1;
   end Val;
end R2_Gen_H25;

-- [M13] Misplaced pragma Elaborate before later with + [H22] + [M12]
with R2_Reent; pragma Elaborate (R2_Reent);
with R2_Rec_Ren, R2_Rec_Task, R2_Ren_Con, R2_Gen_H25, R2_Opt_Q, Text_IO;
procedure Test_42_R2_Subunits is
   -- [H22] Local package spec task with separate package body
   package Loc_Pkg is
      task T is
         entry Ping (V : out Integer);
      end T;
   end Loc_Pkg;

   R1, R2 : Integer := 0;
   OK     : Boolean := True;
   Con_R  : R2_Ren_Con.Var_Rec (Len => 2) := (Len => 2, Data => "AB");
   RC1, RC2, CE : Boolean := False;
   H22_V  : Integer := 0;
   M12_V  : Integer := 0;

   package body Loc_Pkg is separate;
   procedure M12_Sub is separate;
begin
   -- H20
   declare
      task T1;
      task T2;
      task body T1 is begin R2_Reent.Work (1, R1); end T1;
      task body T2 is begin R2_Reent.Sync.Start_T2; R2_Reent.Work (2, R2); end T2;
   begin
      null;
   end;
   if R1 /= 101 or R2 /= 202 then
      Text_IO.Put_Line ("FAIL H20");
      raise Program_Error;
   end if;

   -- H21
   R2_Rec_Ren.Run (3, OK);
   if not OK then
      Text_IO.Put_Line ("FAIL H21");
      raise Program_Error;
   end if;

   -- H22
   Loc_Pkg.T.Ping (H22_V);
   if H22_V /= 77 then
      Text_IO.Put_Line ("FAIL H22");
      raise Program_Error;
   end if;

   -- H25
   if R2_Opt_Q.Res /= 6 then
      Text_IO.Put_Line ("FAIL H25");
      raise Program_Error;
   end if;

   -- M10
   R2_Rec_Task.Run (1);
   if R2_Rec_Task.False_PE_Task then
      Text_IO.Put_Line ("FAIL M10");
      raise Program_Error;
   end if;

   -- M11
   R2_Ren_Con.Check (Con_R, RC1, RC2, CE);
   if not RC1 or not RC2 or not CE or Con_R.Len /= 2 then
      Text_IO.Put_Line ("FAIL M11");
      raise Program_Error;
   end if;

   -- M12
   M12_Sub;
   if M12_V /= 88 then
      Text_IO.Put_Line ("FAIL M12");
      raise Program_Error;
   end if;

   Text_IO.Put_Line ("R2_42_SUBUNITS_TASKING_OK");
end Test_42_R2_Subunits;

separate (Test_42_R2_Subunits)
package body Loc_Pkg is
   task body T is
   begin
      accept Ping (V : out Integer) do
         V := 77;
      end Ping;
   end T;
end Loc_Pkg;

with Test_42_R2_Subunits;
separate (Test_42_R2_Subunits)
procedure M12_Sub is
begin
   M12_V := 88;
end M12_Sub;
