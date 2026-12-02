-- Strict ISO/IEC 8652:1995 self-verifying regression test (Wave 1)
-- Tests strict Ada 95 requirements where GNAT itself diverges from the LRM.
with Ada.Calendar;
with Ada.Exceptions;
with Ada.Text_IO; use Ada.Text_IO;

procedure Strict_Iso_W1 is
   package Tag_Pkg is
      type Base_Rec (D : Integer) is tagged record
         V : Integer := 0;
      end record;
      subtype Base_D1 is Base_Rec (1);
   end Tag_Pkg;

   protected Gate is
      entry Wait_Closed;
      procedure Poke;
   private
      Open : Boolean := False;
   end Gate;

   protected body Gate is
      entry Wait_Closed when Open is
      begin
         null;
      end Wait_Closed;
      procedure Poke is
      begin
         null;
      end Poke;
   end Gate;

   procedure Check (Cond : Boolean; Msg : String) is
   begin
      if not Cond then
         Ada.Exceptions.Raise_Exception (Program_Error'Identity, Msg);
      end if;
   end Check;
begin
   -- 1. RM 9.6(11, 25): Year_Number is 1901 .. 2099; Time_Of(2099, 12, 31, 86400.0) -> Time_Error
   Check (Ada.Calendar.Year_Number'First = 1901, "RM 9.6(11) Year_Number'First");
   Check (Ada.Calendar.Year_Number'Last  = 2099, "RM 9.6(11) Year_Number'Last");
   declare
      T       : Ada.Calendar.Time;
      Got_Err : Boolean := False;
   begin
      begin
         T := Ada.Calendar.Time_Of (2099, 12, 31, 86_400.0);
         if Ada.Calendar.Year (T) = 2099 then
            Got_Err := False;
         end if;
      exception
         when Ada.Calendar.Time_Error =>
            Got_Err := True;
      end;
      Check (Got_Err, "RM 9.6(25) Time_Of upper bound Time_Error");
   end;

   -- 2. RM 4.5.2(30) & RM 4.7(4): Tagged membership & class-wide qualification discriminant check
   declare
      use Tag_Pkg;
      B1       : Base_Rec (1) := (D => 1, V => 10);
      B2       : Base_Rec (2) := (D => 2, V => 20);
      CW1      : Base_Rec'Class := B1;
      CW2      : Base_Rec'Class := B2;
      Qual_Err : Boolean := False;
   begin
      Check (CW1 in Base_D1,       "RM 4.5.2(30) CW1 in Base_D1");
      Check (not (CW2 in Base_D1), "RM 4.5.2(30) CW2 not in Base_D1");
      begin
         declare
            Q : constant Base_D1 := Base_D1'(Base_D1 (CW2));
         begin
            if Q.V = 0 then null; end if;
         end;
      exception
         when Constraint_Error =>
            Qual_Err := True;
      end;
      Check (Qual_Err, "RM 4.7(4) class-wide qualification discriminant check");
   end;

   -- 3. RM 9.7.4(8): Inner ATC with closed entry trigger aborted by outer ATC
   declare
      Outer_Done : Boolean := False;
      Inner_Done : Boolean := False;
   begin
      select
         delay 0.05;
         Outer_Done := True;
      then abort
         select
            Gate.Wait_Closed;
            Inner_Done := True;
         then abort
            loop
               Gate.Poke;
               delay 0.01;
            end loop;
         end select;
      end select;
      Check (Outer_Done,     "RM 9.7.4(8) outer ATC trigger completed");
      Check (not Inner_Done, "RM 9.7.4(8) closed inner ATC trigger must not run");
   end;

   Put_Line ("STRICT_ISO_W1=PASS");
end Strict_Iso_W1;
