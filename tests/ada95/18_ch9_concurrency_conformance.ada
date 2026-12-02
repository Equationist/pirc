with Ada.Text_IO;   use Ada.Text_IO;
with Ada.Calendar;
with Ada.Real_Time;

procedure Test_18_Ch9_Concurrency_Conformance is
   Boom : exception;

   -- Shared deterministic atomic counter for task completion checks
   protected Counter is
      procedure Inc (Delta_V : Integer := 1);
      function Get return Integer;
      procedure Reset;
   private
      Val : Integer := 0;
   end Counter;

   protected body Counter is
      procedure Inc (Delta_V : Integer := 1) is
      begin
         Val := Val + Delta_V;
      end Inc;

      function Get return Integer is
      begin
         return Val;
      end Get;

      procedure Reset is
      begin
         Val := 0;
      end Reset;
   end Counter;

begin
   -- 1. Multi-iteration rendezvous (5 calls) + multi-entry queueing (E1 + E2 out of order + 'Count)
   declare
      task Server is
         entry Call (X : Integer; Y : out Integer);
         entry E1 (V : out Integer);
         entry E2 (V : out Integer);
         entry Go;
      end Server;

      task body Server is
         C1, C2 : Integer := 0;
      begin
         for I in 1 .. 5 loop
            accept Call (X : Integer; Y : out Integer) do
               Y := X * 10 + I;
            end Call;
         end loop;

         accept Go;
         -- Wait briefly until both callers are queued on E1 and E2
         while E1'Count < 1 or else E2'Count < 1 loop
            delay 0.005;
         end loop;
         C1 := E1'Count;
         C2 := E2'Count;
         -- Accept E2 before E1 (out of order!)
         accept E2 (V : out Integer) do
            V := C2 * 100 + 2;
         end E2;
         accept E1 (V : out Integer) do
            V := C1 * 100 + 1;
         end E1;
      end Server;

      Sum : Integer := 0;
      R   : Integer := 0;
      R1, R2 : Integer := 0;
   begin
      for I in 1 .. 5 loop
         Server.Call (I, R);
         Sum := Sum + R;
      end loop;
      Put_Line ("MULTI_REND=" & Integer'Image (Sum));

      declare
         task Caller1;
         task body Caller1 is
         begin
            Server.E1 (R1);
         end Caller1;

         task Caller2;
         task body Caller2 is
         begin
            Server.E2 (R2);
         end Caller2;
      begin
         Server.Go;
      end;
      Put_Line ("MULTI_ENTRY=" & Integer'Image (R1) & "," & Integer'Image (R2));
   end;

   -- 2. Exception inside accept propagating to BOTH caller and acceptor without copying back 'out'
   declare
      Acceptor_Caught : Boolean := False;
      Caller_Caught   : Boolean := False;
      Out_Var         : Integer := 777;
   begin
      declare
         task Fail_Srv is
            entry Do_Work (O : out Integer);
         end Fail_Srv;

         task body Fail_Srv is
         begin
            begin
               accept Do_Work (O : out Integer) do
                  O := 999;
                  raise Boom;
               end Do_Work;
            exception
               when Boom =>
                  Acceptor_Caught := True;
            end;
         end Fail_Srv;
      begin
         begin
            Fail_Srv.Do_Work (Out_Var);
         exception
            when Boom =>
               Caller_Caught := True;
         end;
      end;
      Put_Line ("ACCEPT_EXC=" & Boolean'Image (Caller_Caught) & ","
                & Boolean'Image (Acceptor_Caught) & ","
                & Integer'Image (Out_Var));
   end;

   -- 3. Exception inside protected entry (direct call + proxy-serviced queued call) without mutex leak
   declare
      protected PO_Exc is
         entry Direct_Fail;
         entry Queued_Fail;
         procedure Open;
         function Ping return Integer;
      private
         Is_Open : Boolean := False;
      end PO_Exc;

      protected body PO_Exc is
         entry Direct_Fail when True is
         begin
            raise Boom;
         end Direct_Fail;

         entry Queued_Fail when Is_Open is
         begin
            raise Boom;
         end Queued_Fail;

         procedure Open is
         begin
            Is_Open := True;
         end Open;

         function Ping return Integer is
         begin
            return 42;
         end Ping;
      end PO_Exc;

      Direct_Caught : Boolean := False;
      Queued_Caught : Boolean := False;
   begin
      begin
         PO_Exc.Direct_Fail;
      exception
         when Boom =>
            Direct_Caught := True;
      end;

      declare
         task Waiter;
         task body Waiter is
         begin
            begin
               PO_Exc.Queued_Fail;
            exception
               when Boom =>
                  Queued_Caught := True;
            end;
         end Waiter;
      begin
         delay 0.02;
         PO_Exc.Open;
      end;
      Put_Line ("PO_EXC=" & Boolean'Image (Direct_Caught) & ","
                & Boolean'Image (Queued_Caught) & ","
                & Integer'Image (PO_Exc.Ping));
   end;

   -- 4. Protected function called inside entry barrier (no recursive unlock_service deadlock)
   declare
      protected PO_Fn is
         function Ready return Boolean;
         procedure Arm;
         entry Pass (R : out Integer);
      private
         Flag : Boolean := False;
      end PO_Fn;

      protected body PO_Fn is
         function Ready return Boolean is
         begin
            return Flag;
         end Ready;

         procedure Arm is
         begin
            Flag := True;
         end Arm;

         entry Pass (R : out Integer) when Ready is
         begin
            R := 88;
         end Pass;
      end PO_Fn;

      Res : Integer := 0;
   begin
      declare
         task Armer;
         task body Armer is
         begin
            delay 0.02;
            PO_Fn.Arm;
         end Armer;
      begin
         PO_Fn.Pass (Res);
      end;
      Put_Line ("PO_FN_BARRIER=" & Integer'Image (Res));
   end;

   -- 5. E'Count barrier (2-party barrier)
   declare
      protected Barrier is
         entry Sync;
      private
         Releasing : Boolean := False;
      end Barrier;

      protected body Barrier is
         entry Sync when Sync'Count = 2 or else Releasing is
         begin
            if Sync'Count > 0 then
               Releasing := True;
            else
               Releasing := False;
            end if;
         end Sync;
      end Barrier;

      Passed : Integer := 0;
   begin
      Counter.Reset;
      declare
         task T1;
         task body T1 is
         begin
            Barrier.Sync;
            Counter.Inc;
         end T1;

         task T2;
         task body T2 is
         begin
            Barrier.Sync;
            Counter.Inc;
         end T2;
      begin
         null;
      end;
      Passed := Counter.Get;
      Put_Line ("COUNT_BARRIER=" & Integer'Image (Passed));
   end;

   -- 6. Array of tasks & record containing a task
   declare
      task type Unit_Task;
      task body Unit_Task is
      begin
         Counter.Inc (10);
      end Unit_Task;

      type Task_Arr is array (1 .. 3) of Unit_Task;
      type Task_Rec is record
         Tag : Integer := 1;
         T   : Unit_Task;
      end record;
   begin
      Counter.Reset;
      declare
         Arr : Task_Arr;
         Rec : Task_Rec;
      begin
         null;
      end;
      Put_Line ("ARR_REC_TASKS=" & Integer'Image (Counter.Get));
   end;

   -- 7. Task discriminants & protected discriminants
   declare
      task type Disc_Task (Id : Integer) is
         entry Read_Id (V : out Integer);
      end Disc_Task;

      task body Disc_Task is
      begin
         accept Read_Id (V : out Integer) do
            V := Id * 10;
         end Read_Id;
      end Disc_Task;

      protected type Disc_PO (Init : Integer) is
         function Get return Integer;
      private
         Val : Integer := Init;
      end Disc_PO;

      protected body Disc_PO is
         function Get return Integer is
         begin
            return Val;
         end Get;
      end Disc_PO;

      W : Disc_Task (7);
      P : Disc_PO (123);
      Inside_Id : Integer := 0;
   begin
      W.Read_Id (Inside_Id);
      Put_Line ("DISC_CONC=" & Integer'Image (W.Id) & ","
                & Integer'Image (Inside_Id) & ","
                & Integer'Image (P.Get));
   end;

   -- 8. Protected entry family using family index I in both barrier and entry body
   declare
      type Slot is range 1 .. 3;
      type Flags_Arr is array (Slot) of Boolean;

      protected Fam is
         entry Wait (Slot) (V : out Integer);
         procedure Open (S : Slot);
      private
         Ready : Flags_Arr := (others => False);
      end Fam;

      protected body Fam is
         entry Wait (for I in Slot) (V : out Integer) when Ready (I) is
         begin
            V := Integer (I) * 11;
         end Wait;

         procedure Open (S : Slot) is
         begin
            Ready (S) := True;
         end Open;
      end Fam;

      R2, R3 : Integer := 0;
   begin
      Fam.Open (2);
      Fam.Open (3);
      Fam.Wait (2) (R2);
      Fam.Wait (3) (R3);
      Put_Line ("ENTRY_FAM=" & Integer'Image (R2) & "," & Integer'Image (R3));
   end;

   -- 9. Local protected procedure accessing enclosing variable & local cross-object requeue
   declare
      Local_Var : Integer := 10;

      protected P2 is
         entry Finish (V : in out Integer);
      end P2;

      protected body P2 is
         entry Finish (V : in out Integer) when True is
         begin
            V := V + 5;
         end Finish;
      end P2;

      protected P1 is
         procedure Bump_Local;
         entry Start (V : in out Integer);
      end P1;

      protected body P1 is
         procedure Bump_Local is
         begin
            Local_Var := Local_Var + 25;
         end Bump_Local;

         entry Start (V : in out Integer) when True is
         begin
            V := V * 2;
            requeue P2.Finish;
         end Start;
      end P1;

      RV : Integer := 7;
   begin
      P1.Bump_Local;
      P1.Start (RV);
      Put_Line ("LOCAL_PO_REQ=" & Integer'Image (Local_Var) & "," & Integer'Image (RV));
   end;

   -- 10. Selective accept: all-guards-False Program_Error + or terminate surviving 0.10s
   declare
      All_False_PE : Boolean := False;
      Term_Pinged  : Boolean := False;
   begin
      declare
         task Guard_Task is
            entry Never;
         end Guard_Task;

         task body Guard_Task is
            Flag : Boolean := False;
         begin
            begin
               select
                  when Flag =>
                     accept Never;
               end select;
            exception
               when Program_Error =>
                  All_False_PE := True;
            end;
         end Guard_Task;
      begin
         null;
      end;

      declare
         task Term_Task is
            entry Ping;
         end Term_Task;

         task body Term_Task is
         begin
            loop
               select
                  accept Ping do
                     Term_Pinged := True;
                  end Ping;
               or
                  terminate;
               end select;
            end loop;
         end Term_Task;
      begin
         delay 0.10;
         Term_Task.Ping;
      end;
      Put_Line ("SEL_ACCEPT=" & Boolean'Image (All_False_PE) & ","
                & Boolean'Image (Term_Pinged));
   end;

   -- 11. Real timed task & protected entry calls (or delay 0.04)
   declare
      Task_Timed_Out : Boolean := False;
      PO_Timed_Out   : Boolean := False;

      protected Closed_PO is
         entry Stuck;
      end Closed_PO;

      protected body Closed_PO is
         entry Stuck when False is
         begin
            null;
         end Stuck;
      end Closed_PO;
   begin
      declare
         task Slow_Task is
            entry Never_Ready;
            entry Stop;
         end Slow_Task;

         task body Slow_Task is
         begin
            accept Stop;
         end Slow_Task;
      begin
         select
            Slow_Task.Never_Ready;
         or
            delay 0.04;
            Task_Timed_Out := True;
         end select;
         Slow_Task.Stop;
      end;

      select
         Closed_PO.Stuck;
      or
         delay 0.04;
         PO_Timed_Out := True;
      end select;
      Put_Line ("TIMED_CALL=" & Boolean'Image (Task_Timed_Out) & ","
                & Boolean'Image (PO_Timed_Out));
   end;

   -- 12. Conditional task entry call succeeding against select accept & Tasking_Error on terminated task
   declare
      Cond_OK    : Boolean := False;
      Term_TE    : Boolean := False;
   begin
      declare
         task Ready_T is
            entry Hit;
         end Ready_T;

         task body Ready_T is
         begin
            select
               accept Hit;
            or
               delay 0.5;
            end select;
         end Ready_T;

         task Done_T is
            entry Dead;
         end Done_T;

         task body Done_T is
         begin
            null;
         end Done_T;
      begin
         delay 0.02; -- let Ready_T reach accept and Done_T terminate
         select
            Ready_T.Hit;
            Cond_OK := True;
         else
            Cond_OK := False;
         end select;

         while not Done_T'Terminated loop
            delay 0.005;
         end loop;
         begin
            select
               Done_T.Dead;
            else
               null;
            end select;
         exception
            when Tasking_Error =>
               Term_TE := True;
         end;
      end;
      Put_Line ("COND_TASK=" & Boolean'Image (Cond_OK) & "," & Boolean'Image (Term_TE));
   end;

   -- 13. Task->task requeue, task->protected requeue, conditional protected requeue
   declare
      protected Target_PO is
         entry Finish (V : in out Integer);
         entry Cond_Start (V : in out Integer);
      end Target_PO;

      protected body Target_PO is
         entry Finish (V : in out Integer) when True is
         begin
            V := V + 100;
         end Finish;

         entry Cond_Start (V : in out Integer) when True is
         begin
            V := V + 1;
            if V < 50 then
               requeue Finish;
            end if;
         end Cond_Start;
      end Target_PO;

      task T_Dst is
         entry Step2 (V : in out Integer);
      end T_Dst;

      task body T_Dst is
      begin
         accept Step2 (V : in out Integer) do
            V := V + 50;
         end Step2;
      end T_Dst;

      task T_Src is
         entry To_Task (V : in out Integer);
         entry To_PO (V : in out Integer);
      end T_Src;

      task body T_Src is
      begin
         accept To_Task (V : in out Integer) do
            V := V + 1;
            requeue T_Dst.Step2;
         end To_Task;
         accept To_PO (V : in out Integer) do
            V := V + 2;
            requeue Target_PO.Finish;
         end To_PO;
      end T_Src;

      V1 : Integer := 10;
      V2 : Integer := 20;
      V3 : Integer := 30;
      V4 : Integer := 60;
   begin
      T_Src.To_Task (V1);
      T_Src.To_PO (V2);
      Target_PO.Cond_Start (V3);
      Target_PO.Cond_Start (V4);
      Put_Line ("REQUEUE_ALL=" & Integer'Image (V1) & "," & Integer'Image (V2)
                & "," & Integer'Image (V3) & "," & Integer'Image (V4));
   end;

   -- 14. Exception during task activation raising Tasking_Error in activator
   declare
      Act_TE : Boolean := False;
   begin
      begin
         declare
            function Raise_During_Elab return Integer is
            begin
               raise Boom;
               return 0;
            end Raise_During_Elab;

            task Bad_Act;
            task body Bad_Act is
               X : Integer := Raise_During_Elab;
            begin
               Counter.Inc (X);
            end Bad_Act;
         begin
            null;
         end;
      exception
         when Tasking_Error =>
            Act_TE := True;
      end;
      Put_Line ("ACT_TE=" & Boolean'Image (Act_TE));
   end;

   -- 15. Dynamically allocated task awaited by master completion
   Counter.Reset;
   declare
      task type Dyn_Worker;
      task body Dyn_Worker is
      begin
         delay 0.03;
         Counter.Inc (7);
      end Dyn_Worker;
      type Worker_Ptr is access Dyn_Worker;
      P : Worker_Ptr := new Dyn_Worker;
   begin
      if P /= null then
         null;
      end if;
   end;
   -- Master completion MUST have awaited P before reaching here!
   Put_Line ("DYN_TASK=" & Integer'Image (Counter.Get));

   -- 16. abort on task blocked in accept and delay
   declare
      Woke_Delay : Boolean := False;
      T1_Term, T1_Call : Boolean := False;
      T2_Term, T2_Call : Boolean := False;
   begin
      declare
         task T_Acc is
            entry Hang;
         end T_Acc;

         task body T_Acc is
         begin
            accept Hang;
         end T_Acc;

         task T_Del;
         task body T_Del is
         begin
            delay 5.0;
            Woke_Delay := True;
         end T_Del;
      begin
         delay 0.02;
         abort T_Acc;
         abort T_Del;
         while not (T_Acc'Terminated and then T_Del'Terminated) loop
            delay 0.005;
         end loop;
         T1_Term := T_Acc'Terminated;
         T1_Call := T_Acc'Callable;
         T2_Term := T_Del'Terminated;
         T2_Call := T_Del'Callable;
      end;
      Put_Line ("ABORT=" & Boolean'Image (Woke_Delay) & ","
                & Boolean'Image (T1_Term) & "," & Boolean'Image (T1_Call) & ","
                & Boolean'Image (T2_Term) & "," & Boolean'Image (T2_Call));
   end;

   -- 17. Delay-triggered & entry-triggered select ... then abort
   declare
      Delay_Aborted : Boolean := False;
      Entry_Aborted : Boolean := False;
      protected Trigger is
         entry Fire;
         procedure Go;
      private
         Fired : Boolean := False;
      end Trigger;

      protected body Trigger is
         entry Fire when Fired is
         begin
            null;
         end Fire;

         procedure Go is
         begin
            Fired := True;
         end Go;
      end Trigger;
   begin
      select
         delay 0.03;
         Delay_Aborted := True;
      then abort
         delay 2.0;
      end select;

      declare
         task Firer;
         task body Firer is
         begin
            delay 0.03;
            Trigger.Go;
         end Firer;
      begin
         select
            Trigger.Fire;
            Entry_Aborted := True;
         then abort
            delay 2.0;
         end select;
      end;
      Put_Line ("ATC=" & Boolean'Image (Delay_Aborted) & "," & Boolean'Image (Entry_Aborted));
   end;

   -- 18. Ada.Calendar Clock + 0.03 & Ada.Real_Time delay until in select
   declare
      Cal_OK : Boolean := False;
      RT_OK  : Boolean := False;
      use type Ada.Calendar.Time;
      use type Ada.Real_Time.Time;
   begin
      declare
         task Idle is
            entry Never;
            entry Quit;
         end Idle;

         task body Idle is
         begin
            accept Quit;
         end Idle;
      begin
         select
            Idle.Never;
         or
            delay until Ada.Calendar.Clock + 0.03;
            Cal_OK := True;
         end select;

         select
            Idle.Never;
         or
            delay until Ada.Real_Time.Clock + Ada.Real_Time.Milliseconds (30);
            RT_OK := True;
         end select;
         Idle.Quit;
      end;
      Put_Line ("DELAY_UNTIL_SEL=" & Boolean'Image (Cal_OK) & "," & Boolean'Image (RT_OK));
   end;

   -- 19. declare-block nested task modifying enclosing variable & accept with grouped params
   declare
      Shared_V : Integer := 0;
   begin
      declare
         task Group_T is
            entry Add (X, Y : Integer);
         end Group_T;

         task body Group_T is
         begin
            accept Add (X, Y : Integer) do
               Shared_V := X + Y;
            end Add;
         end Group_T;
      begin
         Group_T.Add (19, 23);
      end;
      Put_Line ("DECL_TASK_GRP=" & Integer'Image (Shared_V));
   end;
end Test_18_Ch9_Concurrency_Conformance;
