-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
-- Pass-6 regression test: Wave W1 (C runtime: tasking entry families, select/delay/abort,
-- Calendar arithmetic, Text_IO/Sequential_IO/Direct_IO error & edge handling).

with Text_IO; use Text_IO;
with Sequential_IO;
with Direct_IO;
with Calendar;

procedure P6_Task_Io_Rt is

   type Pair is record
      A : Integer;
      B : Integer;
   end record;

   type Fam_Idx is range 1 .. 3;

   task Server is
      entry Req (Fam_Idx) (X : Integer; R : out Integer);
      entry Shutdown;
   end Server;

   task type Sleeper is
      entry Ping;
   end Sleeper;

   Res1, Res2 : Integer := 0;
   Sl         : Sleeper;
   T0, T1     : Calendar.Time;
   Yr         : Calendar.Year_Number;
   Mo         : Calendar.Month_Number;
   Dy         : Calendar.Day_Number;
   Sc         : Calendar.Day_Duration;
   TF         : Text_IO.File_Type;
   P_Out      : Pair;
   Buf        : String (1 .. 32);
   Last       : Natural;
   Got_End    : Boolean := False;

   package Seq_P is new Sequential_IO (Pair);
   package Dir_P is new Direct_IO (Pair);

   task body Server is
      Open_Gate : Boolean := True;
      Done      : Boolean := False;
   begin
      while not Done loop
         select
            when Open_Gate =>
               accept Req (1) (X : Integer; R : out Integer) do
                  R := X + 10;
               end Req;
         or
            accept Req (2) (X : Integer; R : out Integer) do
               R := X * 2;
            end Req;
         or
            accept Shutdown do
               Done := True;
            end Shutdown;
         end select;
      end loop;
   end Server;

   task body Sleeper is
   begin
      select
         accept Ping;
      or
         delay 10.0;
      end select;
   end Sleeper;

begin
   -- 1. Entry family + guarded select + conditional entry call + abort
   Server.Req (1) (5, Res1);
   Server.Req (2) (7, Res2);
   if Res1 /= 15 or else Res2 /= 14 then
      Put_Line ("FAIL: entry family");
      return;
   end if;
   select
      Server.Req (3) (1, Res1);
      Put_Line ("FAIL: Req(3) should not be accepted");
      return;
   else
      null;
   end select;
   Server.Shutdown;
   abort Sl;
   delay 0.02;

   -- 2. Calendar Time_Of / Split / arithmetic
   T0 := Calendar.Time_Of (2026, 6, 15, 3600.5);
   T1 := Calendar."+" (T0, 120.25);
   Calendar.Split (T1, Yr, Mo, Dy, Sc);
   if Yr /= 2026 or else Mo /= 6 or else Dy /= 15
     or else Sc < 3720.7 or else Sc > 3720.8
   then
      Put_Line ("FAIL: Calendar Split/+");
      return;
   end if;

   -- 3. Text_IO create/write/reset/read/End_Error/delete
   Create (TF, Out_File, "");
   Put_Line (TF, "hello_p6");
   Reset (TF, In_File);
   Get_Line (TF, Buf, Last);
   if Last /= 8 or else Buf (1 .. 8) /= "hello_p6" then
      Put_Line ("FAIL: Text_IO Get_Line");
      Delete (TF);
      return;
   end if;
   begin
      Get_Line (TF, Buf, Last);
   exception
      when Text_IO.End_Error =>
         Got_End := True;
   end;
   Delete (TF);
   if not Got_End then
      Put_Line ("FAIL: Text_IO End_Error");
      return;
   end if;

   -- 4. Sequential_IO create/write/reset/read/delete
   declare
      SF : Seq_P.File_Type;
      DF : Dir_P.File_Type;
   begin
      Seq_P.Create (SF, Seq_P.Out_File, "");
      Seq_P.Write (SF, (11, 22));
      Seq_P.Write (SF, (33, 44));
      Seq_P.Reset (SF, Seq_P.In_File);
      Seq_P.Read (SF, P_Out);
      if P_Out.A /= 11 or else P_Out.B /= 22 then
         Put_Line ("FAIL: Seq_P read 1");
         Seq_P.Delete (SF);
         return;
      end if;
      Seq_P.Read (SF, P_Out);
      if P_Out.A /= 33 or else P_Out.B /= 44 or else not Seq_P.End_Of_File (SF) then
         Put_Line ("FAIL: Seq_P read 2 / EOF");
         Seq_P.Delete (SF);
         return;
      end if;
      Seq_P.Delete (SF);

      -- 5. Direct_IO random write/read/size/delete
      Dir_P.Create (DF, Dir_P.Inout_File, "");
      Dir_P.Write (DF, (100, 200), To => 2);
      Dir_P.Write (DF, (10, 20), To => 1);
      Dir_P.Read (DF, P_Out, From => 2);
      if P_Out.A /= 100 or else P_Out.B /= 200 or else Integer (Dir_P.Size (DF)) /= 2 then
         Put_Line ("FAIL: Dir_P");
         Dir_P.Delete (DF);
         return;
      end if;
      Dir_P.Delete (DF);
   end;

   Put_Line ("P6_TASK_IO_RT_OK");
end P6_Task_Io_Rt;
