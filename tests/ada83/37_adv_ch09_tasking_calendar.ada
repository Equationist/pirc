-- Adversarial Regression Test 37: Ada 83 Ch. 9 (Tasking, Masters, Entries, Calendar, Delay, Attrs)
-- Covers 15 bugs:
--   BUG-09-01, BUG-09-02, BUG-09-03, 09_4-01, 09_4-02, 09_4-03,
--   BUG-09_5-01, BUG-09_5-03, BUG-09_5-04, BUG-09_5-05, CAL-001, DELAY-001,
--   ADA83-9.9-COUNT-INNER-UNIT, ADA83-9.9-ACCESS-TASK-STORAGE-SIZE,
--   ADA83-9.9-FN-PREFIX-STORAGE-SIZE

-- Library units for BUG-09-02: task in nested package with separate body subunit
package P37_Bug0902_Pkg is
   package Inner is
      task T;
      task T2 is
         entry Ping (V : out Integer);
      end T2;
   end Inner;
end P37_Bug0902_Pkg;

package body P37_Bug0902_Pkg is
   package body Inner is separate;
end P37_Bug0902_Pkg;

separate (P37_Bug0902_Pkg)
package body Inner is
   task body T is
   begin
      null;
   end T;

   task body T2 is
   begin
      accept Ping (V : out Integer) do
         V := 77;
      end Ping;
   end T2;
end Inner;

-- Library units for BUG-09-03: Program_Error activating task in separate subunit before body elab
procedure P37_Bug0903_Host (Caught_PE, Task_Ran : out Boolean) is
   procedure Sub is separate;
begin
   Caught_PE := False;
   Task_Ran := False;
   Sub;
end P37_Bug0903_Host;

separate (P37_Bug0903_Host)
procedure Sub is
   task type TT;
   type Acc is access TT;
   package Trigger is
   end Trigger;

   package body Trigger is
      P : Acc;
   begin
      P := new TT;
   exception
      when Program_Error =>
         Caught_PE := True;
   end Trigger;

   task body TT is
   begin
      Task_Ran := True;
   end TT;
begin
   null;
end Sub;

-- Library units for 09_4-01: separate subunit respects enclosing access-type master (LRM 9.4(3)(a))
procedure P37_0904_01_Host (Early_Term, Ping_OK : out Boolean) is
   task type Worker is
      entry Ping;
   end Worker;
   type W_Ptr is access Worker;
   P       : W_Ptr;
   Is_Term : Boolean := True;
   procedure Spawn is separate;

   task body Worker is
   begin
      select
         accept Ping;
      or
         terminate;
      end select;
   end Worker;
begin
   Early_Term := True;
   Ping_OK := False;
   Spawn;
   delay 0.03;
   Is_Term := P'Terminated;
   Early_Term := Is_Term;
   if not Is_Term then
      P.Ping;
      Ping_OK := True;
   end if;
end P37_0904_01_Host;

separate (P37_0904_01_Host)
procedure Spawn is
   task Local_T;
   task body Local_T is
   begin
      null;
   end Local_T;
begin
   P := new Worker;
end Spawn;

with Text_IO; use Text_IO;
with Calendar;
with System;
with P37_Bug0902_Pkg;
with P37_Bug0903_Host;
with P37_0904_01_Host;

procedure Adv_37_Ch09_Tasking_Calendar is
   Failed : Boolean := False;

   procedure Fail (Msg : String) is
   begin
      Put_Line ("FAIL: " & Msg);
      Failed := True;
   end Fail;

   -- 1. BUG-09-01: nested package with optional body activates tasks at its own body begin
   procedure Test_Bug_09_01 is
      Act       : Boolean := False;
      Inner_Saw : Boolean := False;
      Inner_TE  : Boolean := False;
      Outer_TE  : Boolean := False;

      package Outer is
         task type Ok_T;
         task type Fail_T;
         package Inner_Ok is
            T : Ok_T;
         end Inner_Ok;
         package Inner_Fail is
            T : Fail_T;
         end Inner_Fail;
      end Outer;

      package body Outer is
         function Mark return Integer is
         begin
            Act := True;
            return 1;
         end Mark;

         function Boom return Integer is
         begin
            raise Constraint_Error;
            return 0;
         end Boom;

         task body Ok_T is
            X : Integer := Mark;
         begin
            if X = 0 then
               null;
            end if;
         end Ok_T;

         task body Fail_T is
            X : Integer := Boom;
         begin
            if X = 0 then
               null;
            end if;
         end Fail_T;

         package body Inner_Ok is
         begin
            Inner_Saw := Act;
         end Inner_Ok;

         package body Inner_Fail is
         begin
            null;
         exception
            when Tasking_Error =>
               Inner_TE := True;
         end Inner_Fail;
      begin
         null;
      exception
         when Tasking_Error =>
            Outer_TE := True;
      end Outer;
   begin
      if not Inner_Saw or else not Inner_TE or else Outer_TE then
         Fail ("BUG-09-01: nested pkg task activation/Tasking_Error mismatch");
      end if;
   end Test_Bug_09_01;

   -- 2. BUG-09-02: task in nested package with separate body subunit activates cleanly
   procedure Test_Bug_09_02 is
      V : Integer := 0;
   begin
      P37_Bug0902_Pkg.Inner.T2.Ping (V);
      if V /= 77 then
         Fail ("BUG-09-02: separate nested package task ping failed");
      end if;
   end Test_Bug_09_02;

   -- 3. BUG-09-03: Program_Error when activating task in separate subunit before body elab
   procedure Test_Bug_09_03 is
      Caught_PE : Boolean := False;
      Task_Ran  : Boolean := False;
   begin
      P37_Bug0903_Host (Caught_PE, Task_Ran);
      if not Caught_PE or else Task_Ran then
         Fail ("BUG-09-03: missing Program_Error or unelaborated task ran");
      end if;
   end Test_Bug_09_03;

   -- 4. 09_4-01: separate subunit respects enclosing access-type master
   procedure Test_09_4_01 is
      Early_Term : Boolean := True;
      Ping_OK    : Boolean := False;
   begin
      P37_0904_01_Host (Early_Term, Ping_OK);
      if Early_Term or else not Ping_OK then
         Fail ("09_4-01: task terminated with separate subunit instead of access master");
      end if;
   end Test_09_4_01;

   -- 5. 09_4-02: access-to-formal-limited-private in generic body across recursion
   procedure Test_09_4_02 is
      Spawned : Integer := 0;
      task type Worker is
         entry Ping;
      end Worker;

      generic
         type Item is limited private;
      package Gen_Box is
         procedure Spawn;
      end Gen_Box;

      task body Worker is
      begin
         select
            accept Ping;
         or
            terminate;
         end select;
      end Worker;

      package body Gen_Box is
         type Item_Ptr is access Item;
         P : Item_Ptr;
         procedure Spawn is
         begin
            P := new Item;
            Spawned := Spawned + 1;
         end Spawn;
      end Gen_Box;

      procedure Rec (Depth : Integer) is
         package G is new Gen_Box (Worker);
      begin
         if Depth > 1 then
            Rec (Depth - 1);
         end if;
         G.Spawn;
      end Rec;
   begin
      Rec (3);
      if Spawned /= 3 then
         Fail ("09_4-02: expected 3 recursive generic spawns");
      end if;
   end Test_09_4_02;

   -- 6. 09_4-03: dual instantiations of generic pkg with body access-to-task in nested blocks
   procedure Test_09_4_03 is
      Pings : Integer := 0;
      task type Worker is
         entry Ping;
      end Worker;

      generic
      package Gen_Box is
         procedure Spawn_And_Ping;
      end Gen_Box;

      task body Worker is
      begin
         select
            accept Ping;
         or
            terminate;
         end select;
      end Worker;

      package body Gen_Box is
         type W_Ptr is access Worker;
         P : W_Ptr;
         procedure Spawn_And_Ping is
         begin
            P := new Worker;
            P.Ping;
            Pings := Pings + 1;
         end Spawn_And_Ping;
      end Gen_Box;
   begin
      declare
         package I1 is new Gen_Box;
      begin
         declare
            package I2 is new Gen_Box;
         begin
            I2.Spawn_And_Ping;
         end;
         I1.Spawn_And_Ping;
      end;
      if Pings /= 2 then
         Fail ("09_4-03: dual generic instantiation ping count /= 2");
      end if;
   end Test_09_4_03;

   -- 7. BUG-09_5-01: parameterized entry family indexed by attribute expression
   procedure Test_Bug_09_5_01 is
      type Color is (Red, Green, Blue);
      task T is
         entry E (Color) (V : out Integer);
      end T;
      R1 : Integer := 0;
      R2 : Integer := 0;

      task body T is
      begin
         accept E (Color'First) (V : out Integer) do
            V := 1;
         end E;
         accept E (Color'Last) (V : out Integer) do
            V := 2;
         end E;
      end T;
   begin
      T.E (Color'First) (R1);
      T.E (Color'Last) (R2);
      if R1 /= 1 or else R2 /= 2 then
         Fail ("BUG-09_5-01: entry family attribute index rendezvous mismatch");
      end if;
   end Test_Bug_09_5_01;

   -- 8. BUG-09_5-03: dynamic entry family with 64-bit Long_Integer bounds
   procedure Test_Bug_09_5_03 is
      function Id (X : Long_Integer) return Long_Integer;
      Lo, Hi : Long_Integer;
      A      : Integer := 1;

      function Id (X : Long_Integer) return Long_Integer is
      begin
         return X;
      end Id;
   begin
      Lo := Id (10_000_000_000);
      Hi := Id (10_000_000_002);
      declare
         task T is
            entry E (Long_Integer range Lo .. Hi) (V : in out Integer);
         end T;
         task body T is
         begin
            accept E (Lo) (V : in out Integer) do
               V := V + 10;
            end E;
         end T;
      begin
         T.E (Lo) (A);
      end;
      if A /= 11 then
         Fail ("BUG-09_5-03: 64-bit dynamic entry family A /= 11");
      end if;
   end Test_Bug_09_5_03;

   -- 9. BUG-09_5-04: recursive local task with dynamic entry family bounds
   procedure Test_Bug_09_5_04 is
      Res : array (0 .. 1) of Integer := (0, 0);

      procedure Run (Depth, Lo, Hi : Integer) is
         task T is
            entry E (Lo .. Hi) (V : out Integer);
         end T;
         R : Integer := 0;
         task body T is
         begin
            accept E (Lo) (V : out Integer) do
               V := Lo;
            end E;
         end T;
      begin
         if Depth > 0 then
            Run (Depth - 1, Lo + 10, Hi + 10);
         end if;
         T.E (Lo) (R);
         Res (Depth) := R;
      end Run;
   begin
      Run (1, 1, 3);
      if Res (0) /= 11 or else Res (1) /= 1 then
         Fail ("BUG-09_5-04: recursive dynamic entry family bounds corrupted");
      end if;
   end Test_Bug_09_5_04;

   -- 10. BUG-09_5-05: entry family over Natural must not wrap to Tasking_Error
   procedure Test_Bug_09_5_05 is
      Got_SE    : Boolean := False;
      Got_TE    : Boolean := False;
      Completed : Boolean := False;
   begin
      begin
         declare
            task T is
               entry E (Natural);
            end T;
            task body T is
            begin
               accept E (1);
            end T;
         begin
            T.E (1);
            Completed := True;
         end;
      exception
         when Storage_Error =>
            Got_SE := True;
         when Tasking_Error =>
            Got_TE := True;
      end;
      if Got_TE or else (not Got_SE and then not Completed) then
         Fail ("BUG-09_5-05: Natural entry family raised Tasking_Error or wrong status");
      end if;
   end Test_Bug_09_5_05;

   -- 11. CAL-001: real named numbers (including System.Tick) with Calendar ops
   procedure Test_Cal_001 is
      use Calendar;
      Ten : constant := 10.0;
      T   : Time := Time_Of (2000, 1, 1, Ten);
      S   : Day_Duration;
   begin
      if abs (Seconds (T) - 10.0) > 0.01 then
         Fail ("CAL-001: Time_Of with named real mismatch");
      end if;
      T := T + Ten;
      if abs (Seconds (T) - 20.0) > 0.01 then
         Fail ("CAL-001: T + Ten mismatch");
      end if;
      T := Ten + T;
      if abs (Seconds (T) - 30.0) > 0.01 then
         Fail ("CAL-001: Ten + T mismatch");
      end if;
      T := T - Ten;
      if abs (Seconds (T) - 20.0) > 0.01 then
         Fail ("CAL-001: T - Ten mismatch");
      end if;
      T := Time_Of (2000, 1, 1, System.Tick) + System.Tick;
      T := System.Tick + T - System.Tick;
      S := Seconds (T);
      if S < Duration (System.Tick) then
         Fail ("CAL-001: System.Tick Calendar arithmetic mismatch");
      end if;
   end Test_Cal_001;

   -- 12. DELAY-001: out-of-range real named numbers in delay raise Constraint/Numeric_Error
   procedure Test_Delay_001 is
      Huge_Neg : constant := -1.0E12;
      Huge_Pos : constant := 1.0E12;
      Lit_Exc  : Boolean := False;
      Neg_Exc  : Boolean := False;
      Pos_Exc  : Boolean := False;
   begin
      begin
         delay -1.0E12;
      exception
         when Constraint_Error | Numeric_Error =>
            Lit_Exc := True;
      end;
      begin
         delay Huge_Neg;
      exception
         when Constraint_Error | Numeric_Error =>
            Neg_Exc := True;
      end;
      begin
         delay Huge_Pos;
      exception
         when Constraint_Error | Numeric_Error =>
            Pos_Exc := True;
      end;
      if not Lit_Exc or else not Neg_Exc or else not Pos_Exc then
         Fail ("DELAY-001: out-of-range real named number in delay missed exception");
      end if;
   end Test_Delay_001;

   -- 13. LRM 9.9(5): E'Count inside inner block/accept within task body (B99002C forbids inner subp)
   procedure Test_Count_Inner_Unit is
      Saw_Count : Integer := -1;
      task T is
         entry E;
      end T;

      task body T is
      begin
         accept E do
            declare
               C : constant Integer := E'Count;
            begin
               Saw_Count := C;
            end;
         end E;
      end T;
   begin
      T.E;
      if Saw_Count /= 0 then
         Fail ("LRM 9.9(5): E'Count in inner block /= 0");
      end if;
   end Test_Count_Inner_Unit;

   -- 14. ADA83-9.9-ACCESS-TASK-STORAGE-SIZE: P'Storage_Size derefs task & checks null
   procedure Test_Access_Task_Storage_Size is
      task type TT is
         entry Done;
      end TT;
      for TT'Storage_Size use 32768;
      type TP is access TT;
      for TP'Storage_Size use 4096;
      P_Live  : TP;
      P_Null  : TP := null;
      S_P     : Integer := 0;
      S_Pall  : Integer := 0;
      Tmp     : Integer := 0;
      CE_P    : Boolean := False;
      CE_Pall : Boolean := False;

      task body TT is
      begin
         accept Done;
      end TT;
   begin
      P_Live := new TT;
      S_P := P_Live'Storage_Size;
      S_Pall := P_Live.all'Storage_Size;
      begin
         Tmp := P_Null'Storage_Size;
      exception
         when Constraint_Error =>
            CE_P := True;
      end;
      begin
         Tmp := P_Null.all'Storage_Size;
      exception
         when Constraint_Error =>
            CE_Pall := True;
      end;
      P_Live.Done;
      if S_P /= 32768 or else S_Pall /= 32768
         or else not CE_P or else not CE_Pall or else Tmp /= 0
      then
         Fail ("ADA83-9.9-ACCESS-TASK-STORAGE-SIZE: wrong size or missing null check");
      end if;
   end Test_Access_Task_Storage_Size;

   -- 15. ADA83-9.9-FN-PREFIX-STORAGE-SIZE: parameterless fn returning access-to-task
   procedure Test_Fn_Prefix_Storage_Size is
      task type TT is
         entry Done;
      end TT;
      for TT'Storage_Size use 32768;
      type TP is access TT;
      P : TP;
      S : Integer := 0;

      function Get_P return TP is
      begin
         return P;
      end Get_P;

      task body TT is
      begin
         accept Done;
      end TT;
   begin
      P := new TT;
      S := Get_P'Storage_Size;
      P.Done;
      if S /= 32768 then
         Fail ("ADA83-9.9-FN-PREFIX-STORAGE-SIZE: Get_P'Storage_Size /= 32768");
      end if;
   end Test_Fn_Prefix_Storage_Size;

begin
   Test_Bug_09_01;
   Test_Bug_09_02;
   Test_Bug_09_03;
   Test_09_4_01;
   Test_09_4_02;
   Test_09_4_03;
   Test_Bug_09_5_01;
   Test_Bug_09_5_03;
   Test_Bug_09_5_04;
   Test_Bug_09_5_05;
   Test_Cal_001;
   Test_Delay_001;
   Test_Count_Inner_Unit;
   Test_Access_Task_Storage_Size;
   Test_Fn_Prefix_Storage_Size;

   if Failed then
      raise Program_Error;
   else
      Put_Line ("ADV_37_OK");
   end if;
end Adv_37_Ch09_Tasking_Calendar;
