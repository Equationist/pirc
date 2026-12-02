with Ada.Text_IO;   use Ada.Text_IO;
with Ada.Calendar;  use Ada.Calendar;
with Ada.Real_Time;

procedure Test_11_Requeue_And_Select is
   protected Gate is
      entry Enter_Stage1 (V : in out Integer);
      procedure Open_Stage2;
      function Stage2_Done return Integer;
   private
      entry Stage2 (V : in out Integer);
      Ready : Boolean := False;
      Done  : Integer := 0;
   end Gate;

   protected body Gate is
      entry Enter_Stage1 (V : in out Integer) when True is
      begin
         V := V + 10;
         requeue Stage2 with abort;
      end Enter_Stage1;

      entry Stage2 (V : in out Integer) when Ready is
      begin
         V := V * 2;
         Done := Done + 1;
      end Stage2;

      procedure Open_Stage2 is
      begin
         Ready := True;
      end Open_Stage2;

      function Stage2_Done return Integer is
      begin
         return Done;
      end Stage2_Done;
   end Gate;

   task Worker is
      entry Ping (X : in Integer; Y : out Integer);
   end Worker;

   task body Worker is
      Val : Integer := 5;
   begin
      Gate.Enter_Stage1 (Val);
      select
         accept Ping (X : in Integer; Y : out Integer) do
            Y := X + Val;
         end Ping;
      or
         delay 2.0;
      end select;
   end Worker;

   Res : Integer := 0;
   T0  : constant Ada.Real_Time.Time := Ada.Real_Time.Clock;
   Now : constant Time := Clock;
   Yr  : Year_Number;
   Mo  : Month_Number;
   Dy  : Day_Number;
   Sc  : Day_Duration;
begin
   delay 0.01;
   Gate.Open_Stage2;
   Worker.Ping (7, Res);
   Put_Line ("REQUEUE_RES=" & Integer'Image (Res));
   Put_Line ("STAGE2_DONE=" & Integer'Image (Gate.Stage2_Done));

   -- Verify Ada.Calendar.Time_Of / Split round-trip
   Split (Time_Of (1995, 2, 15, 3661.0), Yr, Mo, Dy, Sc);
   Put_Line ("CAL=" & Integer'Image (Yr) & "/" & Integer'Image (Mo) & "/" & Integer'Image (Dy));
   if Now >= Time_Of (2020, 1, 1, 0.0) then
      Put_Line ("CAL_NOW=OK");
   end if;
   if Ada.Real_Time.">" (Ada.Real_Time.Clock, T0) or else Ada.Real_Time."=" (Ada.Real_Time.Clock, T0) then
      Put_Line ("RT_CLK=OK");
   end if;
end Test_11_Requeue_And_Select;
