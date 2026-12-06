-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 Chapter 9 Tasking Runtime Implementation (replaces ada_task.c).

with Unchecked_Conversion;
with Ada_Rt_Sys;  use Ada_Rt_Sys;
with Ada_Rt_Core;

package body Ada_Rt_Task is

   -- =========================================================================
   -- Constants (all untyped named numbers -> zero elaboration)
   -- =========================================================================

   -- Entry call states
   EC_WAITING       : constant := 0;
   EC_ACCEPTED      : constant := 1;
   EC_DONE          : constant := 2;
   EC_TASKING_ERROR : constant := 3;
   EC_CANCELLED     : constant := 4;

   -- Entry call modes
   EC_MODE_BLOCKING : constant := 0;
   EC_MODE_COND     : constant := 1;
   EC_MODE_TIMED    : constant := 2;

   -- Selective wait alternative kinds
   ALT_CLOSED    : constant := 0;
   ALT_ACCEPT    : constant := 1;
   ALT_DELAY     : constant := 2;
   ALT_TERMINATE : constant := 3;

   -- Task lifecycle states
   TS_CREATED           : constant := 0;
   TS_ACTIVATING        : constant := 1;
   TS_RUNNING           : constant := 2;
   TS_COMPLETED         : constant := 3;
   TS_TERMINATED        : constant := 4;
   TS_ABNORMAL          : constant := 5;
   TS_ACTIVATION_FAILED : constant := 6;

   ADA_ALLOC_STACK_MAX  : constant := 256;
   ALLOC_GID_BASE       : constant := 1_000_000_000;
   MAX_DELAY_NS         : constant := 3_153_600_000 * 1_000_000_000;
   MAX_REALTIME_SLEW_NS : constant := 250_000_000;
   INT_MAX_HALF         : constant := 1_073_741_823;

   -- =========================================================================
   -- Runtime Record & Access Types (all basic decls before bodies!)
   -- =========================================================================

   type Ada_Entry_Call;
   type Call_Ref is access Ada_Entry_Call;

   type Ada_Task;
   type Task_Ref is access Ada_Task;

   type Ada_Master;
   type Master_Ref is access Ada_Master;

   type Ada_Act_Group;
   type Act_Group_Ref is access Ada_Act_Group;

   type Ada_Entry_Call is record
      Entry_Idx      : Integer;
      State          : Integer;
      Refcnt         : Integer;       -- atomic i32
      Caller_Prio    : Integer;
      Saved_Prio     : Integer;
      Is_Cond        : Boolean;
      Saved_Has_Prio : Boolean;
      Prio_Boosted   : Boolean;
      Params         : Long_Integer;
      Prio_Token     : Long_Integer;
      Raised_Exc     : Long_Integer;
      Next           : Call_Ref;
      Prev_Active    : Call_Ref;
   end record;

   type Ada_Entry_Queue is record
      Head  : Call_Ref;
      Tail  : Call_Ref;
      Count : Integer;
   end record;
   type Queue_Ref is access Ada_Entry_Queue;

   type Ada_Task is record
      Thread         : Long_Integer;
      Mtx            : Long_Integer;
      Cv             : Long_Integer;
      Refcnt         : Integer;       -- atomic i32
      State          : Integer;
      Aborted        : Integer;       -- atomic i32
      Priority       : Integer;
      Num_Entries    : Integer;
      Waiting_Entry  : Integer;
      Thread_Started : Boolean;
      Activating     : Boolean;
      Is_Callable    : Boolean;
      Is_Terminated  : Boolean;
      Is_Alloc_Task  : Boolean;
      Wait_Terminate : Boolean;
      Term_Committed : Boolean;
      Has_Priority   : Boolean;
      Stack_Size     : Long_Integer;
      Body_Elab_Flag : Long_Integer;
      Group_Id       : Long_Integer;
      Act_Group      : Act_Group_Ref;
      Body_Fn        : Long_Integer;
      Env            : Long_Integer;
      Init_Display   : Long_Integer;
      Entries        : Long_Integer;  -- Ada_Entry_Queue[Num_Entries]
      Open_Accept    : Long_Integer;  -- U8_Byte[Num_Entries]
      Active_Calls   : Call_Ref;
      Master         : Master_Ref;
      Next_In_Master : Task_Ref;
      Child_Masters  : Master_Ref;
      Waiting_Callee : Task_Ref;
      Waiting_Call   : Call_Ref;
   end record;

   type Ada_Master is record
      Mtx          : Long_Integer;
      Cv           : Long_Integer;
      Tasks        : Task_Ref;
      Owner_Task   : Task_Ref;
      Next_Child   : Master_Ref;
      Active_Count  : Integer;
      Completed     : Boolean;
      Saved_Display : Long_Integer;
   end record;

   type Ada_Act_Group is record
      Pending : Integer;
      Errors  : Integer;
   end record;

   -- Exact 16-byte layout matching @__ada_tls_alloc ([512 x i64] = 256 frames)
   type Alloc_Frame is record
      Master : Master_Ref;
      Gid    : Long_Integer;
   end record;
   type Alloc_Stack_Arr is array (Integer range 0 .. ADA_ALLOC_STACK_MAX - 1) of Alloc_Frame;
   type Alloc_Stack_Ref is access Alloc_Stack_Arr;

   type I32_Ref is access Integer;
   type I64_Ref is access Long_Integer;
   type U8_Ref  is access U8_Byte;

   type Ptr_Stack_64 is array (Integer range 0 .. 63) of Long_Integer;

   type Ptr_Vec is record
      Data      : Long_Integer;
      Stack_Buf : Long_Integer;
      Len       : Integer;
      Cap       : Integer;
   end record;

   type Quiesce_Locks is record
      Masters : Ptr_Vec;
      Tasks   : Ptr_Vec;
   end record;

   -- Pure bitcast pointer conversions (inttoptr / ptrtoint, zero elab)
   function Addr_To_Task      is new Unchecked_Conversion (Long_Integer, Task_Ref);
   function Task_To_Addr      is new Unchecked_Conversion (Task_Ref, Long_Integer);
   function Addr_To_Master    is new Unchecked_Conversion (Long_Integer, Master_Ref);
   function Master_To_Addr    is new Unchecked_Conversion (Master_Ref, Long_Integer);
   function Addr_To_Call      is new Unchecked_Conversion (Long_Integer, Call_Ref);
   function Call_To_Addr      is new Unchecked_Conversion (Call_Ref, Long_Integer);
   function Addr_To_Queue     is new Unchecked_Conversion (Long_Integer, Queue_Ref);
   function Addr_To_Act_Group is new Unchecked_Conversion (Long_Integer, Act_Group_Ref);
   function Addr_To_Alloc_Stk is new Unchecked_Conversion (Long_Integer, Alloc_Stack_Ref);
   function Addr_To_I32       is new Unchecked_Conversion (Long_Integer, I32_Ref);
   function Addr_To_I64       is new Unchecked_Conversion (Long_Integer, I64_Ref);
   function Addr_To_U8        is new Unchecked_Conversion (Long_Integer, U8_Ref);

   -- Zero-initialized .bss globals (no package elaboration code!)
   -- Stored as (prio + 1) so .bss zero means -1 (unset)
   G_Main_Prio_P1       : Integer;
   G_Next_Alloc_Gid_Off : Long_Integer;

   G_Global_Master_Ptr  : Master_Ref;
   G_Global_Master_Once : Integer;

   G_Quiesce_Mtx        : Long_Integer;
   G_Quiesce_Once       : Integer;

   -- =========================================================================
   -- Forward Declarations
   -- =========================================================================

   procedure Cancel_All_Queued_Calls (T : Task_Ref);
   function Unlink_Call_Locked
     (T : Task_Ref; Entry_Idx : Integer; Target : Call_Ref) return Boolean;
   procedure Ada_Task_Abort_Impl
     (T : Task_Ref; Self_Aborted : in out Boolean);

   -- =========================================================================
   -- Low-Level Field, Lock, Array & Lazy-Init Helpers
   -- =========================================================================

   function Current_Task return Task_Ref is
   begin
      return Addr_To_Task (Ada_Pir_Tls_Get (TLS_CURRENT_TASK));
   end Current_Task;

   function Is_Aborted (T : Task_Ref) return Boolean is
   begin
      return Ada_Pir_Atomic_Load_I32 (Long_Integer (T.Aborted'Address)) /= 0;
   end Is_Aborted;

   procedure Lock_Task (T : Task_Ref) is
   begin
      Pir_Os_Mutex_Lock (T.Mtx);
   end Lock_Task;

   procedure Unlock_Task (T : Task_Ref) is
   begin
      Pir_Os_Mutex_Unlock (T.Mtx);
   end Unlock_Task;

   procedure Lock_Master (M : Master_Ref) is
   begin
      Pir_Os_Mutex_Lock (M.Mtx);
   end Lock_Master;

   procedure Unlock_Master (M : Master_Ref) is
   begin
      Pir_Os_Mutex_Unlock (M.Mtx);
   end Unlock_Master;

   function Entry_Q (T : Task_Ref; Idx : Integer) return Queue_Ref is
   begin
      return Addr_To_Queue
        (T.Entries + Long_Integer (Idx) * Long_Integer (Ada_Entry_Queue'Size / 8));
   end Entry_Q;

   function Is_Open_Accept (T : Task_Ref; Idx : Integer) return Boolean is
   begin
      return Addr_To_U8 (T.Open_Accept + Long_Integer (Idx)).all /= 0;
   end Is_Open_Accept;

   procedure Set_Open_Accept (T : Task_Ref; Idx : Integer; Open : Boolean) is
   begin
      if Open then
         Addr_To_U8 (T.Open_Accept + Long_Integer (Idx)).all := 1;
      else
         Addr_To_U8 (T.Open_Accept + Long_Integer (Idx)).all := 0;
      end if;
   end Set_Open_Accept;

   function Load_I32_At (Base : Long_Integer; Idx : Integer) return Integer is
   begin
      return Addr_To_I32 (Base + Long_Integer (Idx) * 4).all;
   end Load_I32_At;

   function Load_I64_At (Base : Long_Integer; Idx : Integer) return Long_Integer is
   begin
      return Addr_To_I64 (Base + Long_Integer (Idx) * 8).all;
   end Load_I64_At;

   function Get_Quiesce_Mtx return Long_Integer is
   begin
      if Ada_Rt_Core.Once_Begin (Long_Integer (G_Quiesce_Once'Address)) then
         G_Quiesce_Mtx := Pir_Os_Mutex_New (0);
         if G_Quiesce_Mtx = 0 then
            Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Quiesce_Once'Address), 0);
            Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
         end if;
         Ada_Rt_Core.Once_Done (Long_Integer (G_Quiesce_Once'Address));
      end if;
      return G_Quiesce_Mtx;
   end Get_Quiesce_Mtx;

   function Try_New_Master return Master_Ref is
      Raw : constant Long_Integer :=
        Pir_Os_Calloc (1, Long_Integer (Ada_Master'Size / 8));
      Mtx : Long_Integer;
      Cv  : Long_Integer;
      M   : Master_Ref;
   begin
      if Raw = 0 then
         return null;
      end if;
      Mtx := Pir_Os_Mutex_New (0);
      Cv  := Pir_Os_Cond_New;
      if Mtx = 0 or else Cv = 0 then
         Pir_Os_Mutex_Free (Mtx);
         Pir_Os_Cond_Free (Cv);
         Pir_Os_Free (Raw);
         return null;
      end if;
      M := Addr_To_Master (Raw);
      M.Mtx := Mtx;
      M.Cv  := Cv;
      return M;
   end Try_New_Master;

   function Global_Master return Long_Integer is
      M : Master_Ref;
   begin
      if Ada_Rt_Core.Once_Begin (Long_Integer (G_Global_Master_Once'Address)) then
         M := Try_New_Master;
         if M = null then
            Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Global_Master_Once'Address), 0);
            Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
         end if;
         G_Global_Master_Ptr := M;
         Ada_Rt_Core.Once_Done (Long_Integer (G_Global_Master_Once'Address));
      end if;
      return Master_To_Addr (G_Global_Master_Ptr);
   end Global_Master;

   function Global_Master_Ref return Master_Ref is
   begin
      return Addr_To_Master (Global_Master);
   end Global_Master_Ref;

   function Current_Caller_Priority return Integer is
      Self : constant Task_Ref := Current_Task;
      P    : Integer;
   begin
      if Self /= null then
         Lock_Task (Self);
         if Self.Has_Priority then
            P := Self.Priority;
         else
            P := -1;
         end if;
         Unlock_Task (Self);
         return P;
      end if;
      return Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Main_Prio_P1'Address)) - 1;
   end Current_Caller_Priority;

   procedure Set_Main_Priority (Prio : Integer) is
      Dummy : Integer;
   begin
      Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Main_Prio_P1'Address), Prio + 1);
      Dummy := Pir_Os_Thread_Set_Prio (Prio);
   end Set_Main_Priority;

   function Get_Active_Master return Long_Integer is
      M : constant Long_Integer := Ada_Pir_Tls_Get (TLS_ACTIVE_MASTER);
   begin
      if M /= 0 then
         return M;
      end if;
      return Global_Master;
   end Get_Active_Master;

   function Set_Active_Master (M : Long_Integer) return Long_Integer is
      Prev : constant Long_Integer := Ada_Pir_Tls_Get (TLS_ACTIVE_MASTER);
   begin
      Ada_Pir_Tls_Set (TLS_ACTIVE_MASTER, M);
      return Prev;
   end Set_Active_Master;

   function Task_Self return Long_Integer is
   begin
      return Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
   end Task_Self;

   function Clamp_Delay_Ns (Ns : Long_Integer) return Long_Integer is
   begin
      if Ns <= 0 then
         return 0;
      end if;
      if Ns > MAX_DELAY_NS then
         return MAX_DELAY_NS;
      end if;
      return Ns;
   end Clamp_Delay_Ns;

   -- =========================================================================
   -- Reference Counting for Ada_Entry_Call & Ada_Task
   -- =========================================================================

   function Entry_Call_Alloc
     (Entry_Idx : Integer; Params : Long_Integer; Is_Cond : Boolean)
      return Call_Ref
   is
      Raw : constant Long_Integer :=
        Pir_Os_Calloc (1, Long_Integer (Ada_Entry_Call'Size / 8));
      C   : Call_Ref;
   begin
      if Raw = 0 then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      C := Addr_To_Call (Raw);
      C.Entry_Idx   := Entry_Idx;
      C.Params      := Params;
      C.State       := EC_WAITING;
      C.Is_Cond     := Is_Cond;
      C.Refcnt      := 1;
      C.Caller_Prio := Current_Caller_Priority;
      return C;
   end Entry_Call_Alloc;

   procedure Entry_Call_Retain (C : Call_Ref) is
      Dummy : Integer;
   begin
      if C /= null then
         Dummy := Ada_Pir_Atomic_Add_I32 (Long_Integer (C.Refcnt'Address), 1);
      end if;
   end Entry_Call_Retain;

   procedure Entry_Call_Release (C : Call_Ref) is
      Rem_C : Integer;
   begin
      if C /= null then
         Rem_C := Ada_Pir_Atomic_Sub_I32 (Long_Integer (C.Refcnt'Address), 1);
         if Rem_C = 0 then
            Pir_Os_Free (Call_To_Addr (C));
         end if;
      end if;
   end Entry_Call_Release;

   procedure Task_Retain (T : Task_Ref) is
      Dummy : Integer;
   begin
      if T /= null then
         Dummy := Ada_Pir_Atomic_Add_I32 (Long_Integer (T.Refcnt'Address), 1);
      end if;
   end Task_Retain;

   procedure Task_Release (T : Task_Ref) is
      Rem_T : Integer;
   begin
      if T /= null then
         Rem_T := Ada_Pir_Atomic_Sub_I32 (Long_Integer (T.Refcnt'Address), 1);
         if Rem_T = 0 then
            Pir_Os_Mutex_Free (T.Mtx);
            Pir_Os_Cond_Free (T.Cv);
            Pir_Os_Free (T.Entries);
            Pir_Os_Free (T.Open_Accept);
            Pir_Os_Free (Task_To_Addr (T));
         end if;
      end if;
   end Task_Release;

   -- =========================================================================
   -- Dynamic Pointer Vector & Task Snapshotting
   -- =========================================================================

   procedure Ptr_Vec_Init_Heap (V : out Ptr_Vec) is
   begin
      V.Data      := 0;
      V.Stack_Buf := 0;
      V.Len       := 0;
      V.Cap       := 0;
   end Ptr_Vec_Init_Heap;

   procedure Ptr_Vec_Init_Stack
     (V : out Ptr_Vec; Stack_Addr : Long_Integer; Stack_Cap : Integer)
   is
   begin
      V.Data      := Stack_Addr;
      V.Stack_Buf := Stack_Addr;
      V.Len       := 0;
      V.Cap       := Stack_Cap;
   end Ptr_Vec_Init_Stack;

   procedure Ptr_Vec_Free (V : in out Ptr_Vec) is
   begin
      if V.Data /= 0 and then V.Data /= V.Stack_Buf then
         Pir_Os_Free (V.Data);
      end if;
      V.Data := 0;
      V.Len  := 0;
      V.Cap  := 0;
   end Ptr_Vec_Free;

   procedure Ptr_Vec_Push
     (V        : in out Ptr_Vec;
      Val      : Long_Integer;
      Init_Cap : Integer;
      Ok       : out Boolean)
   is
      Ncap : Integer;
      Nb   : Long_Integer;
   begin
      if V.Len >= V.Cap then
         if V.Cap > INT_MAX_HALF then
            Ok := False;
            return;
         end if;
         if V.Cap > 0 then
            Ncap := V.Cap * 2;
         else
            Ncap := Init_Cap;
         end if;
         if V.Stack_Buf /= 0 and then V.Data = V.Stack_Buf then
            Nb := Pir_Os_Alloc (Long_Integer (Ncap) * 8);
            if Nb = 0 then
               Ok := False;
               return;
            end if;
            Ada_Pir_Memcpy (Nb, V.Stack_Buf, Long_Integer (V.Len) * 8);
         else
            Nb := Pir_Os_Realloc (V.Data, Long_Integer (Ncap) * 8);
            if Nb = 0 then
               Ok := False;
               return;
            end if;
         end if;
         V.Data := Nb;
         V.Cap  := Ncap;
      end if;
      Addr_To_I64 (V.Data + Long_Integer (V.Len) * 8).all := Val;
      V.Len := V.Len + 1;
      Ok := True;
   end Ptr_Vec_Push;

   procedure Snapshot_Master_Tasks
     (Cm : Master_Ref; Exclude : Task_Ref; Deps : in out Ptr_Vec)
   is
      Dt : Task_Ref;
      Ok : Boolean;
   begin
      Lock_Master (Cm);
      Dt := Cm.Tasks;
      while Dt /= null loop
         if Dt /= Exclude then
            Ptr_Vec_Push (Deps, Task_To_Addr (Dt), 64, Ok);
            if Ok then
               Task_Retain (Dt);
            end if;
         end if;
         Dt := Dt.Next_In_Master;
      end loop;
      Unlock_Master (Cm);
   end Snapshot_Master_Tasks;

   procedure Abort_And_Free_Snapshot
     (Deps : in out Ptr_Vec; Self_Aborted : in out Boolean)
   is
      Dep_T : Task_Ref;
   begin
      for I in Integer range 0 .. Deps.Len - 1 loop
         Dep_T := Addr_To_Task (Load_I64_At (Deps.Data, I));
         Ada_Task_Abort_Impl (Dep_T, Self_Aborted);
         Task_Release (Dep_T);
      end loop;
      Ptr_Vec_Free (Deps);
   end Abort_And_Free_Snapshot;

   -- =========================================================================
   -- Call Cancellation & Activation Accounting
   -- =========================================================================

   procedure Cancel_Queued_Calls_Only (T : Task_Ref) is
      Q   : Queue_Ref;
      C   : Call_Ref;
      Nxt : Call_Ref;
   begin
      for I in Integer range 0 .. T.Num_Entries - 1 loop
         Q := Entry_Q (T, I);
         C := Q.Head;
         while C /= null loop
            Nxt     := C.Next;
            C.Next  := null;
            C.State := EC_TASKING_ERROR;
            Entry_Call_Release (C);
            C := Nxt;
         end loop;
         Q.Head  := null;
         Q.Tail  := null;
         Q.Count := 0;
      end loop;
      Pir_Os_Cond_Broadcast (T.Cv);
   end Cancel_Queued_Calls_Only;

   procedure Cancel_Active_Calls_Only (T : Task_Ref) is
      Ac   : Call_Ref := T.Active_Calls;
      Prev : Call_Ref;
   begin
      while Ac /= null loop
         Prev           := Ac.Prev_Active;
         Ac.Prev_Active := null;
         if Ac.State = EC_ACCEPTED then
            Ac.State := EC_TASKING_ERROR;
         end if;
         Entry_Call_Release (Ac);
         Ac := Prev;
      end loop;
      T.Active_Calls := null;
      Pir_Os_Cond_Broadcast (T.Cv);
   end Cancel_Active_Calls_Only;

   procedure Cancel_All_Queued_Calls (T : Task_Ref) is
   begin
      Cancel_Queued_Calls_Only (T);
      Cancel_Active_Calls_Only (T);
   end Cancel_All_Queued_Calls;

   procedure Terminate_Unactivated_Task_Locked (M : Master_Ref; T : Task_Ref) is
   begin
      T.State         := TS_TERMINATED;
      T.Is_Callable   := False;
      T.Is_Terminated := True;
      Cancel_All_Queued_Calls (T);
      if M /= null and then M.Active_Count > 0 then
         M.Active_Count := M.Active_Count - 1;
      end if;
   end Terminate_Unactivated_Task_Locked;

   procedure Task_Account_Activation_Locked
     (M : Master_Ref; T : Task_Ref; Failed : Boolean)
   is
      Grp : constant Act_Group_Ref := T.Act_Group;
   begin
      if Grp /= null then
         Grp.Pending := Grp.Pending - 1;
         if Failed then
            Grp.Errors := Grp.Errors + 1;
         end if;
         T.Act_Group := null;
      end if;
      Pir_Os_Cond_Broadcast (M.Cv);
   end Task_Account_Activation_Locked;

   procedure Account_Master_Activation
     (T : Task_Ref; Was_Act : Boolean; Failed : Boolean)
   is
      M : constant Master_Ref := T.Master;
   begin
      if M /= null and then Was_Act then
         Lock_Master (M);
         Task_Account_Activation_Locked (M, T, Failed);
         Unlock_Master (M);
      end if;
   end Account_Master_Activation;

   function Spawn_Task_Thread (T : Task_Ref) return Boolean is
      Prio : Integer := -1;
      Thr  : Long_Integer;
   begin
      if T.Has_Priority then
         Prio := T.Priority;
      end if;
      Thr := Pir_Os_Thread_Spawn
        (Long_Integer (Task_Thread_Trampoline'Address),
         Task_To_Addr (T), T.Stack_Size, Prio);
      if Thr = 0 then
         return False;
      end if;
      T.Thread := Thr;
      return True;
   end Spawn_Task_Thread;

   -- =========================================================================
   -- Lock-All-Then-Commit Distributed Quiescence / Termination (LRM 9.4)
   -- =========================================================================

   function Task_Has_Pending_Open_Accept_Locked (T : Task_Ref) return Boolean is
   begin
      for E in Integer range 0 .. T.Num_Entries - 1 loop
         if Is_Open_Accept (T, E) and then Entry_Q (T, E).Count > 0 then
            return True;
         end if;
      end loop;
      return False;
   end Task_Has_Pending_Open_Accept_Locked;

   procedure Ql_Init (Ql : out Quiesce_Locks) is
   begin
      Ptr_Vec_Init_Heap (Ql.Masters);
      Ptr_Vec_Init_Heap (Ql.Tasks);
   end Ql_Init;

   procedure Ql_Unlock_All (Ql : in out Quiesce_Locks) is
      I : Integer;
   begin
      I := Ql.Tasks.Len - 1;
      while I >= 0 loop
         Unlock_Task (Addr_To_Task (Load_I64_At (Ql.Tasks.Data, I)));
         I := I - 1;
      end loop;
      I := Ql.Masters.Len - 1;
      while I >= 0 loop
         Unlock_Master (Addr_To_Master (Load_I64_At (Ql.Masters.Data, I)));
         I := I - 1;
      end loop;
      Ptr_Vec_Free (Ql.Tasks);
      Ptr_Vec_Free (Ql.Masters);
   end Ql_Unlock_All;

   procedure Master_Tree_Lock_And_Check
     (M                 : Master_Ref;
      Require_Completed : Boolean;
      Ql                : in out Quiesce_Locks;
      Ok                : out Boolean)
   is
      T      : Task_Ref;
      Cm     : Master_Ref;
      Sub_Ok : Boolean;
   begin
      Lock_Master (M);
      Ptr_Vec_Push (Ql.Masters, Master_To_Addr (M), 32, Sub_Ok);
      if not Sub_Ok then
         Unlock_Master (M);
         Ok := False;
         return;
      end if;
      if Require_Completed and then not M.Completed then
         Ok := False;
         return;
      end if;
      T := M.Tasks;
      while T /= null loop
         Lock_Task (T);
         Ptr_Vec_Push (Ql.Tasks, Task_To_Addr (T), 64, Sub_Ok);
         if not Sub_Ok then
            Unlock_Task (T);
            Ok := False;
            return;
         end if;
         if not T.Is_Terminated then
            if ((not T.Wait_Terminate
                 and then T.State /= TS_COMPLETED
                 and then T.State /= TS_ACTIVATION_FAILED)
                or else Task_Has_Pending_Open_Accept_Locked (T))
            then
               Ok := False;
               return;
            end if;
            Cm := T.Child_Masters;
            while Cm /= null loop
               Master_Tree_Lock_And_Check (Cm, False, Ql, Sub_Ok);
               if not Sub_Ok then
                  Ok := False;
                  return;
               end if;
               Cm := Cm.Next_Child;
            end loop;
         end if;
         T := T.Next_In_Master;
      end loop;
      Ok := True;
   end Master_Tree_Lock_And_Check;

   procedure Check_Quiescence_Tree_Under_Qmtx (Start : Master_Ref) is
      Chain_Stack : Ptr_Stack_64;
      Chain       : Ptr_Vec;
      Cur         : Master_Ref := Start;
      Ok          : Boolean;
      I           : Integer;
      M           : Master_Ref;
      Ql          : Quiesce_Locks;
      T           : Task_Ref;
   begin
      if Start = null then
         return;
      end if;
      Ptr_Vec_Init_Stack (Chain, Long_Integer (Chain_Stack'Address), 64);
      while Cur /= null loop
         Ptr_Vec_Push (Chain, Master_To_Addr (Cur), 64, Ok);
         if not Ok then
            exit;
         end if;
         if Cur.Owner_Task /= null then
            Cur := Cur.Owner_Task.Master;
         else
            Cur := null;
         end if;
      end loop;

      I := Chain.Len - 1;
      while I >= 0 loop
         M := Addr_To_Master (Load_I64_At (Chain.Data, I));
         Ql_Init (Ql);
         Master_Tree_Lock_And_Check (M, True, Ql, Ok);
         if Ok and then M.Active_Count > 0 then
            for Ti in Integer range 0 .. Ql.Tasks.Len - 1 loop
               T := Addr_To_Task (Load_I64_At (Ql.Tasks.Data, Ti));
               if not T.Is_Terminated and then T.Wait_Terminate then
                  T.Term_Committed := True;
                  T.Is_Callable    := False;
                  Cancel_Queued_Calls_Only (T);
                  Pir_Os_Cond_Broadcast (T.Cv);
               end if;
            end loop;
            Ql_Unlock_All (Ql);
            exit;
         end if;
         Ql_Unlock_All (Ql);
         I := I - 1;
      end loop;

      Ptr_Vec_Free (Chain);
   end Check_Quiescence_Tree_Under_Qmtx;

   procedure Trigger_Quiescence_Check (M : Master_Ref) is
      Qmtx : constant Long_Integer := Get_Quiesce_Mtx;
   begin
      Pir_Os_Mutex_Lock (Qmtx);
      Check_Quiescence_Tree_Under_Qmtx (M);
      Pir_Os_Mutex_Unlock (Qmtx);
   end Trigger_Quiescence_Check;

   procedure Finish_Master_Quiesce_Under_Qmtx (M : Master_Ref; Qmtx : Long_Integer) is
      Still_Active : constant Boolean := (M.Active_Count > 0);
      Has_Owner    : constant Boolean := (M.Owner_Task /= null);
   begin
      Pir_Os_Cond_Broadcast (M.Cv);
      Unlock_Master (M);
      if Still_Active or else Has_Owner then
         Check_Quiescence_Tree_Under_Qmtx (M);
      end if;
      Pir_Os_Mutex_Unlock (Qmtx);
   end Finish_Master_Quiesce_Under_Qmtx;

   procedure Master_Decrement_Active_And_Quiesce
     (M : Master_Ref; T : Task_Ref; Account_Act : Boolean; Act_Failed : Boolean)
   is
      Qmtx : Long_Integer;
   begin
      if M = null then
         return;
      end if;
      Qmtx := Get_Quiesce_Mtx;
      Pir_Os_Mutex_Lock (Qmtx);
      Lock_Master (M);
      if Account_Act then
         Task_Account_Activation_Locked (M, T, Act_Failed);
      end if;
      if M.Active_Count > 0 then
         M.Active_Count := M.Active_Count - 1;
      end if;
      Finish_Master_Quiesce_Under_Qmtx (M, Qmtx);
   end Master_Decrement_Active_And_Quiesce;

   -- =========================================================================
   -- Task Finish Cleanup, Abort Self Exit & Thread Trampoline
   -- =========================================================================

   procedure Task_Finish_Cleanup (Self : Task_Ref) is
      Was_Activating : Boolean;
      Was_Aborted    : Boolean;
   begin
      Lock_Task (Self);
      Was_Activating := Self.Activating
        or else (Self.State = TS_ACTIVATING) or else (Self.State = TS_CREATED);
      Self.Activating    := False;
      Was_Aborted        := Is_Aborted (Self);
      Self.Is_Callable   := False;
      Self.Is_Terminated := True;
      Self.State         := TS_TERMINATED;
      Cancel_All_Queued_Calls (Self);
      Unlock_Task (Self);

      Master_Decrement_Active_And_Quiesce
        (Self.Master, Self, Was_Activating, Was_Aborted);
      Ada_Pir_Tls_Set (TLS_CURRENT_TASK, 0);
   end Task_Finish_Cleanup;

   procedure Abort_Exit_Self (Self : Task_Ref) is
      Alloc_Stk  : constant Alloc_Stack_Ref := Addr_To_Alloc_Stk (Ada_Pir_Tls_Alloc_Buf);
      Sp         : Integer;
      Cm         : Master_Ref;
      Deps_Stack : Ptr_Stack_64;
      Deps       : Ptr_Vec;
      Dummy_Self : Boolean;
      Stk        : Long_Integer;
   begin
      Sp := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
      while Sp > 0 loop
         Master_Abort_Since (Master_To_Addr (Alloc_Stk (Sp - 1).Master), Alloc_Stk (Sp - 1).Gid);
         Sp := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
      end loop;

      Lock_Task (Self);
      Cancel_Active_Calls_Only (Self);
      Unlock_Task (Self);
      Task_Completed (Task_To_Addr (Self));

      loop
         Lock_Task (Self);
         Cm := Self.Child_Masters;
         Unlock_Task (Self);
         if Cm = null then
            exit;
         end if;
         Ptr_Vec_Init_Stack (Deps, Long_Integer (Deps_Stack'Address), 64);
         Snapshot_Master_Tasks (Cm, Self, Deps);
         Dummy_Self := False;
         Abort_And_Free_Snapshot (Deps, Dummy_Self);
         Master_Abort_Unactivated (Master_To_Addr (Cm));
      end loop;

      Task_Finish_Cleanup (Self);
      Stk := Ada_Pir_Tls_Get (TLS_TASK_ALT_STK);
      if Stk /= 0 then
         Ada_Pir_Tls_Set (TLS_TASK_ALT_STK, 0);
         Ada_Rt_Core.Uninstall_Stack_Overflow_Handler (Stk);
      end if;
      Pir_Os_Thread_Exit;
   end Abort_Exit_Self;

   procedure Check_Abort is
      Self : constant Task_Ref := Current_Task;
   begin
      if Self /= null and then Is_Aborted (Self) then
         Abort_Exit_Self (Self);
      end if;
   end Check_Abort;

   procedure Task_Thread_Trampoline (Arg : Long_Integer) is
      Self    : constant Task_Ref := Addr_To_Task (Arg);
      Alt_Stk : Long_Integer;
   begin
      Ada_Pir_Tls_Set (TLS_CURRENT_TASK, Arg);
      Ada_Pir_Tls_Set (TLS_SUBU_DISPLAY, Self.Init_Display);
      Alt_Stk := Ada_Rt_Core.Install_Stack_Overflow_Handler;
      Ada_Pir_Tls_Set (TLS_TASK_ALT_STK, Alt_Stk);

      if Self.Body_Fn /= 0 then
         Ada_Pir_Call_Task_Body (Self.Body_Fn, Self.Env, Arg);
      end if;

      Task_Finish_Cleanup (Self);
      Ada_Pir_Tls_Set (TLS_SUBU_DISPLAY, 0);
      Ada_Pir_Tls_Set (TLS_TASK_ALT_STK, 0);
      Ada_Rt_Core.Uninstall_Stack_Overflow_Handler (Alt_Stk);
   end Task_Thread_Trampoline;

   -- =========================================================================
   -- Master Management
   -- =========================================================================

   procedure Unlink_Child_Master (M : Master_Ref) is
      Owner : constant Task_Ref := M.Owner_Task;
      Prev  : Master_Ref := null;
      Cur   : Master_Ref;
   begin
      if Owner = null then
         return;
      end if;
      Lock_Task (Owner);
      Cur := Owner.Child_Masters;
      while Cur /= null loop
         if Cur = M then
            if Prev = null then
               Owner.Child_Masters := M.Next_Child;
            else
               Prev.Next_Child := M.Next_Child;
            end if;
            exit;
         end if;
         Prev := Cur;
         Cur  := Cur.Next_Child;
      end loop;
      M.Owner_Task := null;
      M.Next_Child := null;
      Unlock_Task (Owner);
   end Unlink_Child_Master;

   function Master_Enter return Long_Integer is
      M    : constant Master_Ref := Try_New_Master;
      Self : Task_Ref;
   begin
      if M = null then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      Self := Current_Task;
      if Self /= null then
         Lock_Task (Self);
         M.Owner_Task       := Self;
         M.Next_Child       := Self.Child_Masters;
         Self.Child_Masters := M;
         Unlock_Task (Self);
      end if;
      return Master_To_Addr (M);
   end Master_Enter;

   procedure Master_Set_Display (Master_Ptr : Long_Integer) is
      M : Master_Ref;
   begin
      if Master_Ptr = 0 then
         return;
      end if;
      M := Addr_To_Master (Master_Ptr);
      Lock_Master (M);
      M.Saved_Display := Ada_Pir_Tls_Get (TLS_SUBU_DISPLAY);
      Unlock_Master (M);
   end Master_Set_Display;

   procedure Task_Set_Elab_Flag (Task_Ptr : Long_Integer; Flag : Long_Integer) is
      T : Task_Ref;
   begin
      if Task_Ptr = 0 then
         return;
      end if;
      T := Addr_To_Task (Task_Ptr);
      Lock_Task (T);
      T.Body_Elab_Flag := Flag;
      Unlock_Task (T);
   end Task_Set_Elab_Flag;

   procedure Task_Set_Group (Task_Ptr : Long_Integer; Gid : Long_Integer) is
      T         : Task_Ref;
      Sp        : Integer;
      Alloc_Stk : Alloc_Stack_Ref;
   begin
      if Task_Ptr = 0 then
         return;
      end if;
      T := Addr_To_Task (Task_Ptr);
      Sp := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
      if Sp > 0 then
         Alloc_Stk := Addr_To_Alloc_Stk (Ada_Pir_Tls_Alloc_Buf);
         if Alloc_Stk (Sp - 1).Master = T.Master then
            return;
         end if;
      end if;
      Lock_Task (T);
      T.Group_Id := Gid;
      Unlock_Task (T);
   end Task_Set_Group;

   procedure Task_Set_Priority (Task_Ptr : Long_Integer; Prio : Integer) is
      T : Task_Ref;
   begin
      if Task_Ptr = 0 then
         return;
      end if;
      T := Addr_To_Task (Task_Ptr);
      Lock_Task (T);
      T.Has_Priority := True;
      T.Priority     := Prio;
      Unlock_Task (T);
   end Task_Set_Priority;

   procedure Task_Set_Stack_Size (Task_Ptr : Long_Integer; Bytes : Long_Integer) is
      T : Task_Ref;
   begin
      if Task_Ptr = 0 or else Bytes <= 0 then
         return;
      end if;
      T := Addr_To_Task (Task_Ptr);
      Lock_Task (T);
      T.Stack_Size := Bytes;
      Unlock_Task (T);
   end Task_Set_Stack_Size;

   function Start_Task_Activation_Locked
     (M : Master_Ref; T : Task_Ref; Grp : Act_Group_Ref; Owner_Aborted : Boolean)
      return Boolean
   is
   begin
      if T.State /= TS_CREATED then
         return False;
      end if;
      if Is_Aborted (T) or else Owner_Aborted then
         Terminate_Unactivated_Task_Locked (M, T);
         return True;
      end if;
      T.State          := TS_ACTIVATING;
      T.Activating     := True;
      T.Act_Group      := Grp;
      Grp.Pending      := Grp.Pending + 1;
      T.Is_Callable    := True;
      if T.Is_Alloc_Task and then M.Saved_Display /= 0 then
         T.Init_Display := M.Saved_Display;
      else
         T.Init_Display := Ada_Pir_Tls_Get (TLS_SUBU_DISPLAY);
      end if;
      T.Thread_Started := True;
      if not Spawn_Task_Thread (T) then
         T.Thread_Started := False;
         T.Activating     := False;
         T.Act_Group      := null;
         Grp.Pending      := Grp.Pending - 1;
         Grp.Errors       := Grp.Errors + 1;
         Terminate_Unactivated_Task_Locked (M, T);
         return True;
      end if;
      return False;
   end Start_Task_Activation_Locked;

   procedure Wait_Activation_Group_And_Finish
     (M : Master_Ref; Grp : Act_Group_Ref; Terminated_Any : Boolean)
   is
      Had_Err : Boolean;
   begin
      if Terminated_Any then
         Pir_Os_Cond_Broadcast (M.Cv);
      end if;
      while Grp.Pending > 0 loop
         Pir_Os_Cond_Wait (M.Cv, M.Mtx);
      end loop;
      Had_Err := (Grp.Errors > 0);
      Unlock_Master (M);
      if Terminated_Any then
         Trigger_Quiescence_Check (M);
      end if;
      Check_Abort;
      if Had_Err then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;
   end Wait_Activation_Group_And_Finish;

   function Task_Matches_Group
     (T : Task_Ref; Match_Gid : Boolean; Gid : Long_Integer) return Boolean
   is
   begin
      if Match_Gid then
         return T.Group_Id = Gid;
      end if;
      return not T.Is_Alloc_Task;
   end Task_Matches_Group;

   procedure Master_Activate_Impl
     (Master_Addr : Long_Integer; Match_Gid : Boolean; Gid : Long_Integer)
   is
      M              : Master_Ref;
      Unelab         : Boolean := False;
      T              : Task_Ref;
      Terminated_Any : Boolean := False;
      Grp_Obj        : Ada_Act_Group;
      Grp            : Act_Group_Ref;
      Owner_Aborted  : Boolean;
   begin
      Check_Abort;
      if Master_Addr = 0 then
         return;
      end if;
      M := Addr_To_Master (Master_Addr);
      Lock_Master (M);

      T := M.Tasks;
      while T /= null loop
         Lock_Task (T);
         if Task_Matches_Group (T, Match_Gid, Gid)
           and then T.State = TS_CREATED
           and then T.Body_Elab_Flag /= 0
           and then Addr_To_U8 (T.Body_Elab_Flag).all = 0
         then
            Unelab := True;
         end if;
         Unlock_Task (T);
         T := T.Next_In_Master;
      end loop;

      if Unelab then
         T := M.Tasks;
         while T /= null loop
            Lock_Task (T);
            if Task_Matches_Group (T, Match_Gid, Gid)
              and then T.State = TS_CREATED
            then
               Terminate_Unactivated_Task_Locked (M, T);
               Terminated_Any := True;
            end if;
            Unlock_Task (T);
            T := T.Next_In_Master;
         end loop;
         Pir_Os_Cond_Broadcast (M.Cv);
         Unlock_Master (M);
         if Terminated_Any then
            Trigger_Quiescence_Check (M);
         end if;
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
         return;
      end if;

      Grp_Obj.Pending := 0;
      Grp_Obj.Errors  := 0;
      Grp             := Addr_To_Act_Group (Long_Integer (Grp_Obj'Address));
      Owner_Aborted   := (M.Owner_Task /= null) and then Is_Aborted (M.Owner_Task);

      T := M.Tasks;
      while T /= null loop
         Lock_Task (T);
         if Task_Matches_Group (T, Match_Gid, Gid)
           and then Start_Task_Activation_Locked (M, T, Grp, Owner_Aborted)
         then
            Terminated_Any := True;
         end if;
         Unlock_Task (T);
         T := T.Next_In_Master;
      end loop;

      Wait_Activation_Group_And_Finish (M, Grp, Terminated_Any);
   end Master_Activate_Impl;

   procedure Master_Activate_Group (Master_Ptr : Long_Integer; Gid : Long_Integer) is
   begin
      Master_Activate_Impl (Master_Ptr, True, Gid);
   end Master_Activate_Group;

   procedure Master_Activate (Master_Ptr : Long_Integer) is
   begin
      Master_Activate_Impl (Master_Ptr, False, 0);
   end Master_Activate;

   procedure Master_Finish_And_Free (Master_Addr : Long_Integer; Abort_Created : Boolean) is
      M     : Master_Ref;
      Qmtx  : Long_Integer;
      T     : Task_Ref;
      List  : Task_Ref;
      Nxt   : Task_Ref;
      Dummy : Integer;
   begin
      if Master_Addr = 0 then
         return;
      end if;
      M    := Addr_To_Master (Master_Addr);
      Qmtx := Get_Quiesce_Mtx;

      Pir_Os_Mutex_Lock (Qmtx);
      Lock_Master (M);
      if Abort_Created then
         T := M.Tasks;
         while T /= null loop
            Lock_Task (T);
            if T.State = TS_CREATED then
               Terminate_Unactivated_Task_Locked (M, T);
            end if;
            Unlock_Task (T);
            T := T.Next_In_Master;
         end loop;
      end if;
      M.Completed := True;
      Unlock_Master (M);
      Check_Quiescence_Tree_Under_Qmtx (M);
      Pir_Os_Mutex_Unlock (Qmtx);

      Lock_Master (M);
      while M.Active_Count > 0 loop
         Pir_Os_Cond_Wait (M.Cv, M.Mtx);
      end loop;
      List := M.Tasks;
      Unlock_Master (M);

      T := List;
      while T /= null loop
         if T.Thread_Started then
            Dummy            := Pir_Os_Thread_Join (T.Thread);
            T.Thread         := 0;
            T.Thread_Started := False;
         end if;
         T := T.Next_In_Master;
      end loop;

      if M /= G_Global_Master_Ptr then
         Pir_Os_Mutex_Lock (Qmtx);
         Unlink_Child_Master (M);
         Pir_Os_Mutex_Unlock (Qmtx);
         Lock_Master (M);
         M.Tasks := null;
         Unlock_Master (M);

         -- Clear dependent tasks' Master links BEFORE freeing M so no concurrent
         -- inspector can dereference a freed master pointer.
         T := List;
         while T /= null loop
            Nxt := T.Next_In_Master;
            Lock_Task (T);
            T.Master         := null;
            T.Next_In_Master := null;
            Unlock_Task (T);
            Task_Release (T);
            T := Nxt;
         end loop;

         Pir_Os_Mutex_Free (M.Mtx);
         Pir_Os_Cond_Free (M.Cv);
         Pir_Os_Free (Master_To_Addr (M));
      end if;
   end Master_Finish_And_Free;

   procedure Master_Leave (Master_Ptr : Long_Integer) is
   begin
      Master_Finish_And_Free (Master_Ptr, False);
   end Master_Leave;

   procedure Master_Abort_Unactivated (Master_Ptr : Long_Integer) is
   begin
      Master_Finish_And_Free (Master_Ptr, True);
   end Master_Abort_Unactivated;

   function Master_Mark (Master_Ptr : Long_Integer) return Long_Integer is
      M         : Master_Ref := Addr_To_Master (Master_Ptr);
      Sp        : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
      Gid       : Long_Integer;
      Alloc_Stk : Alloc_Stack_Ref;
   begin
      if M = null then
         M := Global_Master_Ref;
      end if;
      if Sp >= ADA_ALLOC_STACK_MAX then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      Gid := ALLOC_GID_BASE
        + Ada_Pir_Atomic_Add_I64 (Long_Integer (G_Next_Alloc_Gid_Off'Address), 1);
      Alloc_Stk          := Addr_To_Alloc_Stk (Ada_Pir_Tls_Alloc_Buf);
      Alloc_Stk (Sp).Master := M;
      Alloc_Stk (Sp).Gid    := Gid;
      Ada_Pir_Tls_Set (TLS_ALLOC_SP, Long_Integer (Sp + 1));
      return Gid;
   end Master_Mark;

   procedure Pop_Alloc_Frame (Gid : Long_Integer) is
      Sp        : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
      Alloc_Stk : constant Alloc_Stack_Ref := Addr_To_Alloc_Stk (Ada_Pir_Tls_Alloc_Buf);
      I         : Integer := Sp - 1;
   begin
      while I >= 0 loop
         if Alloc_Stk (I).Gid = Gid then
            for J in Integer range I .. Sp - 2 loop
               Alloc_Stk (J).Master := Alloc_Stk (J + 1).Master;
               Alloc_Stk (J).Gid    := Alloc_Stk (J + 1).Gid;
            end loop;
            Ada_Pir_Tls_Set (TLS_ALLOC_SP, Long_Integer (Sp - 1));
            exit;
         end if;
         I := I - 1;
      end loop;
   end Pop_Alloc_Frame;

   procedure Master_Activate_Since (Master_Ptr : Long_Integer; Mark : Long_Integer) is
      M : Long_Integer := Master_Ptr;
   begin
      Pop_Alloc_Frame (Mark);
      if M = 0 then
         M := Global_Master;
      end if;
      Master_Activate_Group (M, Mark);
   end Master_Activate_Since;

   procedure Master_Abort_Since (Master_Ptr : Long_Integer; Mark : Long_Integer) is
      M    : Master_Ref := Addr_To_Master (Master_Ptr);
      Qmtx : Long_Integer;
      T    : Task_Ref;
   begin
      Pop_Alloc_Frame (Mark);
      if M = null then
         M := Global_Master_Ref;
      end if;
      Qmtx := Get_Quiesce_Mtx;
      Pir_Os_Mutex_Lock (Qmtx);
      Lock_Master (M);
      T := M.Tasks;
      while T /= null loop
         Lock_Task (T);
         if T.Group_Id = Mark and then T.State = TS_CREATED then
            Terminate_Unactivated_Task_Locked (M, T);
         end if;
         Unlock_Task (T);
         T := T.Next_In_Master;
      end loop;
      Finish_Master_Quiesce_Under_Qmtx (M, Qmtx);
   end Master_Abort_Since;

   -- =========================================================================
   -- Task Creation, Activation, Completion, Abort, Attributes
   -- =========================================================================

   function Task_Create_Impl
     (Master_Ptr       : Long_Integer;
      Body_Fn          : Long_Integer;
      Env              : Long_Integer;
      Num_Entries      : Integer;
      Force_Alloc_Task : Boolean) return Task_Ref
   is
      M         : Master_Ref := Addr_To_Master (Master_Ptr);
      Nent      : Integer := Num_Entries;
      T_Raw     : Long_Integer;
      Entries   : Long_Integer;
      Open_Acc  : Long_Integer;
      T         : Task_Ref;
      Sp        : Integer;
      Alloc_Stk : Alloc_Stack_Ref;
   begin
      if M = null then
         M := Global_Master_Ref;
      end if;
      if Nent <= 0 then
         Nent := 1;
      end if;
      T_Raw    := Pir_Os_Calloc (1, Long_Integer (Ada_Task'Size / 8));
      Entries  := Pir_Os_Calloc (Long_Integer (Nent), Long_Integer (Ada_Entry_Queue'Size / 8));
      Open_Acc := Pir_Os_Calloc (Long_Integer (Nent), 1);
      if T_Raw = 0 or else Entries = 0 or else Open_Acc = 0 then
         Pir_Os_Free (Entries);
         Pir_Os_Free (Open_Acc);
         Pir_Os_Free (T_Raw);
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;

      T := Addr_To_Task (T_Raw);
      declare
         Tmtx_New : constant Long_Integer := Pir_Os_Mutex_New (0);
         Tcv_New  : constant Long_Integer := Pir_Os_Cond_New;
      begin
         if Tmtx_New = 0 or else Tcv_New = 0 then
            Pir_Os_Mutex_Free (Tmtx_New);
            Pir_Os_Cond_Free (Tcv_New);
            Pir_Os_Free (Entries);
            Pir_Os_Free (Open_Acc);
            Pir_Os_Free (T_Raw);
            Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
         end if;
         T.Mtx := Tmtx_New;
         T.Cv  := Tcv_New;
      end;

      T.Refcnt        := 1;
      T.State         := TS_CREATED;
      T.Is_Callable   := True;
      T.Is_Terminated := False;
      T.Body_Fn       := Body_Fn;
      T.Env           := Env;
      T.Num_Entries   := Nent;
      T.Entries       := Entries;
      T.Open_Accept   := Open_Acc;
      T.Master        := M;

      if Force_Alloc_Task then
         T.Is_Alloc_Task := True;
      else
         Sp := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
         if Sp > 0 then
            Alloc_Stk := Addr_To_Alloc_Stk (Ada_Pir_Tls_Alloc_Buf);
            if Alloc_Stk (Sp - 1).Master = M then
               T.Group_Id      := Alloc_Stk (Sp - 1).Gid;
               T.Is_Alloc_Task := True;
            end if;
         end if;
      end if;

      Lock_Master (M);
      T.Next_In_Master := M.Tasks;
      M.Tasks          := T;
      M.Active_Count   := M.Active_Count + 1;
      Unlock_Master (M);

      return T;
   end Task_Create_Impl;

   function Task_Create
     (Master_Ptr : Long_Integer; Body_Fn : Long_Integer;
      Env : Long_Integer; Num_Entries : Integer) return Long_Integer
   is
   begin
      return Task_To_Addr (Task_Create_Impl (Master_Ptr, Body_Fn, Env, Num_Entries, False));
   end Task_Create;

   function Task_Create_And_Activate
     (Master_Ptr : Long_Integer; Body_Fn : Long_Integer;
      Env : Long_Integer; Num_Entries : Integer) return Long_Integer
   is
      T              : Task_Ref;
      M              : Master_Ref;
      Grp_Obj        : Ada_Act_Group;
      Grp            : Act_Group_Ref;
      Owner_Aborted  : Boolean;
      Terminated_Any : Boolean;
   begin
      Check_Abort;
      T               := Task_Create_Impl (Master_Ptr, Body_Fn, Env, Num_Entries, True);
      M               := T.Master;
      Grp_Obj.Pending := 0;
      Grp_Obj.Errors  := 0;
      Grp             := Addr_To_Act_Group (Long_Integer (Grp_Obj'Address));
      Lock_Master (M);
      Lock_Task (T);
      Owner_Aborted  := (M.Owner_Task /= null) and then Is_Aborted (M.Owner_Task);
      Terminated_Any := Start_Task_Activation_Locked (M, T, Grp, Owner_Aborted);
      Unlock_Task (T);
      Wait_Activation_Group_And_Finish (M, Grp, Terminated_Any);
      return Task_To_Addr (T);
   end Task_Create_And_Activate;

   procedure Task_Activated (Self_Ptr : Long_Integer) is
      T       : constant Task_Ref := Addr_To_Task (Self_Ptr);
      Was_Act : Boolean;
      Ab      : Boolean;
   begin
      if T = null then
         return;
      end if;
      Lock_Task (T);
      Was_Act      := T.Activating;
      T.Activating := False;
      if T.State = TS_ACTIVATING then
         T.State := TS_RUNNING;
      end if;
      Ab := Is_Aborted (T);
      Unlock_Task (T);

      Account_Master_Activation (T, Was_Act, Ab);
      if Ab and then T = Current_Task then
         Abort_Exit_Self (T);
      end if;
   end Task_Activated;

   procedure Task_Activation_Failed (Self_Ptr : Long_Integer) is
      T       : constant Task_Ref := Addr_To_Task (Self_Ptr);
      Was_Act : Boolean;
   begin
      if T = null then
         return;
      end if;
      Lock_Task (T);
      Was_Act       := T.Activating;
      T.Activating  := False;
      T.State       := TS_ACTIVATION_FAILED;
      T.Is_Callable := False;
      if T.Child_Masters = null then
         T.Is_Terminated := True;
      end if;
      Cancel_All_Queued_Calls (T);
      Unlock_Task (T);

      Account_Master_Activation (T, Was_Act, True);
   end Task_Activation_Failed;

   procedure Task_Completed (Self_Ptr : Long_Integer) is
      T    : Task_Ref := Addr_To_Task (Self_Ptr);
      Qmtx : Long_Integer;
      M    : Master_Ref;
   begin
      if T = null then
         T := Current_Task;
      end if;
      if T = null then
         return;
      end if;
      Qmtx := Get_Quiesce_Mtx;
      Pir_Os_Mutex_Lock (Qmtx);
      Lock_Task (T);
      T.Is_Callable := False;
      if T.State = TS_RUNNING or else T.State = TS_ACTIVATING or else T.State = TS_ABNORMAL then
         T.State := TS_COMPLETED;
      end if;
      Cancel_All_Queued_Calls (T);
      M := T.Master;
      Unlock_Task (T);
      if M /= null then
         Check_Quiescence_Tree_Under_Qmtx (M);
      end if;
      Pir_Os_Mutex_Unlock (Qmtx);
   end Task_Completed;

   function Try_Cancel_Waiting_Call_Locked
     (T : Task_Ref; Entry_Idx : Integer; Call_P : Call_Ref) return Boolean
   is
   begin
      if Call_P.State = EC_WAITING
        and then Unlink_Call_Locked (T, Entry_Idx, Call_P)
      then
         Call_P.State := EC_CANCELLED;
         Entry_Call_Release (Call_P);
         Pir_Os_Cond_Broadcast (T.Cv);
         return True;
      end if;
      return False;
   end Try_Cancel_Waiting_Call_Locked;

   function Try_Cancel_Call_Under_Qmtx
     (T                   : Task_Ref;
      Entry_Idx           : Integer;
      Call_P              : Call_Ref;
      Keep_Locked_On_Fail : Boolean) return Boolean
   is
      Qmtx      : constant Long_Integer := Get_Quiesce_Mtx;
      Cancelled : Boolean;
      Wt        : Boolean := False;
      Cm        : Master_Ref := null;
   begin
      Pir_Os_Mutex_Lock (Qmtx);
      Lock_Task (T);
      Cancelled := Try_Cancel_Waiting_Call_Locked (T, Entry_Idx, Call_P);
      if Cancelled then
         Wt := T.Wait_Terminate;
         Cm := T.Master;
      end if;
      if Cancelled or else not Keep_Locked_On_Fail then
         Unlock_Task (T);
      end if;
      if Cancelled and then Wt and then Cm /= null then
         Check_Quiescence_Tree_Under_Qmtx (Cm);
      end if;
      Pir_Os_Mutex_Unlock (Qmtx);
      return Cancelled;
   end Try_Cancel_Call_Under_Qmtx;

   procedure Snapshot_Waiting_Callee_Locked
     (T       : Task_Ref;
      Callee  : out Task_Ref;
      C_Entry : out Integer;
      C_Call  : out Call_Ref)
   is
      L_Callee : constant Task_Ref := T.Waiting_Callee;
      L_Call   : constant Call_Ref := T.Waiting_Call;
   begin
      Task_Retain (L_Callee);
      Entry_Call_Retain (L_Call);
      Callee  := L_Callee;
      C_Entry := T.Waiting_Entry;
      C_Call  := L_Call;
   end Snapshot_Waiting_Callee_Locked;

   procedure Unlink_And_Release_Waiting_Callee
     (Self      : Task_Ref;
      Callee_Io : in out Task_Ref;
      C_Entry   : Integer;
      C_Call_Io : in out Call_Ref)
   is
      Dummy : Boolean;
   begin
      if Callee_Io /= null and then Callee_Io /= Self and then C_Call_Io /= null then
         Dummy := Try_Cancel_Call_Under_Qmtx (Callee_Io, C_Entry, C_Call_Io, False);
      end if;
      if Callee_Io /= null then
         Task_Release (Callee_Io);
         Callee_Io := null;
      end if;
      if C_Call_Io /= null then
         Entry_Call_Release (C_Call_Io);
         C_Call_Io := null;
      end if;
   end Unlink_And_Release_Waiting_Callee;

   procedure Abort_Exit_If_Self_Aborted (Self_Aborted : Boolean) is
      Cur : constant Task_Ref := Current_Task;
   begin
      if Cur /= null and then (Self_Aborted or else Is_Aborted (Cur)) then
         Abort_Exit_Self (Cur);
      end if;
   end Abort_Exit_If_Self_Aborted;

   procedure Ada_Task_Abort_Impl
     (T : Task_Ref; Self_Aborted : in out Boolean)
   is
      Callee      : Task_Ref := null;
      C_Entry     : Integer := 0;
      C_Call      : Call_Ref := null;
      Was_Created : Boolean := False;
      Deps_Stack  : Ptr_Stack_64;
      Deps        : Ptr_Vec;
      Cm          : Master_Ref;
      M           : Master_Ref;
   begin
      if T = null then
         return;
      end if;
      Ptr_Vec_Init_Stack (Deps, Long_Integer (Deps_Stack'Address), 64);

      Lock_Task (T);
      if not T.Is_Terminated then
         Ada_Pir_Atomic_Store_I32 (Long_Integer (T.Aborted'Address), 1);
         Snapshot_Waiting_Callee_Locked (T, Callee, C_Entry, C_Call);
      end if;
      Unlock_Task (T);

      Unlink_And_Release_Waiting_Callee (T, Callee, C_Entry, C_Call);

      Lock_Task (T);
      if not T.Is_Terminated then
         Ada_Pir_Atomic_Store_I32 (Long_Integer (T.Aborted'Address), 1);
         T.Is_Callable := False;
         if T.State = TS_CREATED then
            Was_Created     := True;
            T.State         := TS_TERMINATED;
            T.Is_Terminated := True;
         elsif T.State /= TS_COMPLETED and then T.State /= TS_ACTIVATION_FAILED then
            T.State := TS_ABNORMAL;
         end if;
         Snapshot_Waiting_Callee_Locked (T, Callee, C_Entry, C_Call);
         Cancel_Queued_Calls_Only (T);
         Pir_Os_Cond_Broadcast (T.Cv);
      end if;
      Cm := T.Child_Masters;
      while Cm /= null loop
         Snapshot_Master_Tasks (Cm, T, Deps);
         Cm := Cm.Next_Child;
      end loop;
      Unlock_Task (T);

      Unlink_And_Release_Waiting_Callee (T, Callee, C_Entry, C_Call);

      M := T.Master;
      if Was_Created and then M /= null then
         Master_Decrement_Active_And_Quiesce (M, T, True, False);
      end if;

      Abort_And_Free_Snapshot (Deps, Self_Aborted);

      if T = Current_Task then
         Self_Aborted := True;
      end if;
   end Ada_Task_Abort_Impl;

   procedure Task_Abort (Task_Ptr : Long_Integer) is
      Self_Aborted : Boolean := False;
   begin
      Check_Abort;
      if Task_Ptr = 0 then
         return;
      end if;
      Ada_Task_Abort_Impl (Addr_To_Task (Task_Ptr), Self_Aborted);
      Abort_Exit_If_Self_Aborted (Self_Aborted);
   end Task_Abort;

   procedure Task_Abort_List (Tasks : Long_Integer; Count : Integer) is
      Self_Aborted : Boolean := False;
      T            : Task_Ref;
   begin
      Check_Abort;
      if Tasks = 0 or else Count <= 0 then
         return;
      end if;
      for I in Integer range 0 .. Count - 1 loop
         T := Addr_To_Task (Load_I64_At (Tasks, I));
         if T /= null then
            Ada_Task_Abort_Impl (T, Self_Aborted);
         end if;
      end loop;
      Abort_Exit_If_Self_Aborted (Self_Aborted);
   end Task_Abort_List;

   function Task_Callable (Task_Ptr : Long_Integer) return Boolean is
      T : Task_Ref;
      R : Boolean;
   begin
      if Task_Ptr = 0 then
         return False;
      end if;
      T := Addr_To_Task (Task_Ptr);
      Lock_Task (T);
      R := T.Is_Callable;
      Unlock_Task (T);
      return R;
   end Task_Callable;

   function Task_Terminated (Task_Ptr : Long_Integer) return Boolean is
      T : Task_Ref;
      R : Boolean;
   begin
      if Task_Ptr = 0 then
         return True;
      end if;
      T := Addr_To_Task (Task_Ptr);
      Lock_Task (T);
      R := T.Is_Terminated;
      Unlock_Task (T);
      return R;
   end Task_Terminated;

   function Entry_Count (Task_Ptr : Long_Integer; Entry_Idx : Integer) return Integer is
      T : Task_Ref;
      C : Integer;
   begin
      if Task_Ptr = 0 or else Entry_Idx < 0 then
         return 0;
      end if;
      T := Addr_To_Task (Task_Ptr);
      if Entry_Idx >= T.Num_Entries then
         return 0;
      end if;
      Lock_Task (T);
      C := Entry_Q (T, Entry_Idx).Count;
      Unlock_Task (T);
      return C;
   end Entry_Count;

   -- =========================================================================
   -- Delay Statement (LRM 9.6)
   -- =========================================================================

   function Delay_Remaining_Ns
     (End_Mono : Long_Integer; Start_Real : Long_Integer; Dur_Ns : Long_Integer)
      return Long_Integer
   is
      Rem_Ns   : constant Long_Integer := End_Mono - Pir_Os_Clock_Mono_Ns;
      Rem_Real : Long_Integer;
   begin
      if Rem_Ns > 0 then
         return Rem_Ns;
      end if;
      Rem_Real := Dur_Ns - (Pir_Os_Clock_Wall_Ns - Start_Real);
      if Rem_Real > 0 and then Rem_Real <= MAX_REALTIME_SLEW_NS then
         return Rem_Real;
      end if;
      return 0;
   end Delay_Remaining_Ns;

   procedure Delay_Ns (Duration_Ns : Long_Integer) is
      Dur        : constant Long_Integer := Clamp_Delay_Ns (Duration_Ns);
      Self       : constant Task_Ref := Current_Task;
      End_Mono   : Long_Integer;
      Start_Real : Long_Integer;
      Rem_Ns     : Long_Integer;
      Rc         : Integer;
   begin
      if Self /= null then
         Lock_Task (Self);
         if Is_Aborted (Self) then
            Unlock_Task (Self);
            Abort_Exit_Self (Self);
         end if;
         if Dur > 0 then
            End_Mono   := Pir_Os_Clock_Mono_Ns + Dur;
            Start_Real := Pir_Os_Clock_Wall_Ns;
            while not Is_Aborted (Self) loop
               Rem_Ns := Delay_Remaining_Ns (End_Mono, Start_Real, Dur);
               if Rem_Ns <= 0 then
                  exit;
               end if;
               Rc := Pir_Os_Cond_Timedwait_Ns (Self.Cv, Self.Mtx, Rem_Ns);
               if Rc /= PIR_OK and then Rc /= PIR_ERR_TIMEDOUT and then Rc /= PIR_ERR_INTR then
                  exit;
               end if;
            end loop;
            if Is_Aborted (Self) then
               Unlock_Task (Self);
               Abort_Exit_Self (Self);
            end if;
         end if;
         Unlock_Task (Self);
         return;
      end if;

      if Dur <= 0 then
         return;
      end if;
      End_Mono   := Pir_Os_Clock_Mono_Ns + Dur;
      Start_Real := Pir_Os_Clock_Wall_Ns;
      loop
         Rem_Ns := Delay_Remaining_Ns (End_Mono, Start_Real, Dur);
         if Rem_Ns <= 0 then
            exit;
         end if;
         Pir_Os_Sleep_Ns (Rem_Ns);
      end loop;
   end Delay_Ns;

   -- =========================================================================
   -- Entry Calls & Rendezvous (LRM 9.5, 9.7.2, 9.7.3)
   -- =========================================================================

   procedure Enqueue_Call_Locked
     (T : Task_Ref; Entry_Idx : Integer; C : Call_Ref)
   is
      Q : constant Queue_Ref := Entry_Q (T, Entry_Idx);
   begin
      Entry_Call_Retain (C);
      C.Next := null;
      if Q.Tail /= null then
         Q.Tail.Next := C;
      else
         Q.Head := C;
      end if;
      Q.Tail  := C;
      Q.Count := Q.Count + 1;
   end Enqueue_Call_Locked;

   function Unlink_Call_Locked
     (T : Task_Ref; Entry_Idx : Integer; Target : Call_Ref) return Boolean
   is
      Q    : constant Queue_Ref := Entry_Q (T, Entry_Idx);
      Prev : Call_Ref := null;
      Cur  : Call_Ref := Q.Head;
   begin
      while Cur /= null loop
         if Cur = Target then
            if Prev /= null then
               Prev.Next := Cur.Next;
            else
               Q.Head := Cur.Next;
            end if;
            if Q.Tail = Cur then
               Q.Tail := Prev;
            end if;
            Cur.Next := null;
            Q.Count  := Q.Count - 1;
            return True;
         end if;
         Prev := Cur;
         Cur  := Cur.Next;
      end loop;
      return False;
   end Unlink_Call_Locked;

   function Dequeue_Call_Locked
     (T : Task_Ref; Entry_Idx : Integer) return Call_Ref
   is
      Q : constant Queue_Ref := Entry_Q (T, Entry_Idx);
      C : constant Call_Ref  := Q.Head;
   begin
      if C = null then
         return null;
      end if;
      Q.Head := C.Next;
      if Q.Head = null then
         Q.Tail := null;
      end if;
      C.Next  := null;
      Q.Count := Q.Count - 1;
      return C;
   end Dequeue_Call_Locked;

   procedure Entry_Call_Register_Waiter
     (Self : Task_Ref; T : Task_Ref; Entry_Idx : Integer; Call_P : Call_Ref)
   is
   begin
      if Self = null then
         return;
      end if;
      Lock_Task (Self);
      if Is_Aborted (Self) then
         Unlock_Task (Self);
         Entry_Call_Release (Call_P);
         Abort_Exit_Self (Self);
      end if;
      Self.Waiting_Callee := T;
      Self.Waiting_Entry  := Entry_Idx;
      Self.Waiting_Call   := Call_P;
      Unlock_Task (Self);
   end Entry_Call_Register_Waiter;

   procedure Entry_Call_Finish_Waiter
     (Self : Task_Ref; Call_P : Call_Ref; Do_Check_Abort : Boolean)
   is
      Ab : Boolean := False;
   begin
      if Self /= null then
         Lock_Task (Self);
         Self.Waiting_Callee := null;
         Self.Waiting_Call   := null;
         if Do_Check_Abort then
            Ab := Is_Aborted (Self);
         end if;
         Unlock_Task (Self);
         Entry_Call_Release (Call_P);
         if Ab then
            Abort_Exit_Self (Self);
         end if;
      else
         Entry_Call_Release (Call_P);
      end if;
   end Entry_Call_Finish_Waiter;

   procedure Entry_Call_Lock_Target_Or_Bail
     (Self : Task_Ref; T : Task_Ref; Call_P : Call_Ref)
   is
   begin
      Lock_Task (T);
      if Self /= null and then Is_Aborted (Self) then
         Unlock_Task (T);
         Entry_Call_Finish_Waiter (Self, Call_P, False);
         Abort_Exit_Self (Self);
      end if;
      if not T.Is_Callable then
         Unlock_Task (T);
         Entry_Call_Finish_Waiter (Self, Call_P, False);
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;
   end Entry_Call_Lock_Target_Or_Bail;

   function Cancel_Timed_Call_Locked
     (T : Task_Ref; Entry_Idx : Integer; Call_P : Call_Ref) return Boolean
   is
   begin
      if not T.Wait_Terminate then
         if Try_Cancel_Waiting_Call_Locked (T, Entry_Idx, Call_P) then
            Unlock_Task (T);
            return True;
         end if;
         return False;
      end if;

      Unlock_Task (T);
      return Try_Cancel_Call_Under_Qmtx (T, Entry_Idx, Call_P, True);
   end Cancel_Timed_Call_Locked;

   function Entry_Call_Common
     (Target_Ptr : Long_Integer; Entry_Idx : Integer;
      Params : Long_Integer; Mode_In : Integer; Delay_Val : Long_Integer)
      return Integer
   is
      Mode        : Integer := Mode_In;
      Self        : Task_Ref;
      T           : constant Task_Ref := Addr_To_Task (Target_Ptr);
      Call_P      : Call_Ref;
      End_Mono    : Long_Integer := 0;
      Rem_Ns      : Long_Integer;
      Cancel_Now  : Boolean;
      Rc          : Integer;
      Final_State : Integer;
      Exc         : Long_Integer;
   begin
      if Mode = EC_MODE_TIMED and then Delay_Val <= 0 then
         Mode := EC_MODE_COND;
      end if;
      Self := Current_Task;
      if Self /= null and then Is_Aborted (Self) then
         Abort_Exit_Self (Self);
      end if;

      if T = null or else Entry_Idx < 0 or else Entry_Idx >= T.Num_Entries then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;

      Call_P := Entry_Call_Alloc (Entry_Idx, Params, Mode = EC_MODE_COND);
      if Mode = EC_MODE_TIMED then
         End_Mono := Pir_Os_Clock_Mono_Ns + Clamp_Delay_Ns (Delay_Val);
      end if;

      Entry_Call_Register_Waiter (Self, T, Entry_Idx, Call_P);
      Entry_Call_Lock_Target_Or_Bail (Self, T, Call_P);

      if Mode = EC_MODE_COND then
         if not Is_Open_Accept (T, Entry_Idx)
           or else Entry_Q (T, Entry_Idx).Count > 0
         then
            Unlock_Task (T);
            Entry_Call_Finish_Waiter (Self, Call_P, True);
            return 0;
         end if;
      end if;

      Enqueue_Call_Locked (T, Entry_Idx, Call_P);
      Pir_Os_Cond_Broadcast (T.Cv);

      if Mode = EC_MODE_TIMED then
         while Call_P.State = EC_WAITING loop
            Rem_Ns     := End_Mono - Pir_Os_Clock_Mono_Ns;
            Cancel_Now := (Rem_Ns <= 0);
            if not Cancel_Now then
               Rc := Pir_Os_Cond_Timedwait_Ns (T.Cv, T.Mtx, Rem_Ns);
               Cancel_Now := (Rc /= PIR_OK and then Rc /= PIR_ERR_TIMEDOUT and then Rc /= PIR_ERR_INTR);
            end if;
            if Cancel_Now then
               if Cancel_Timed_Call_Locked (T, Entry_Idx, Call_P) then
                  Entry_Call_Finish_Waiter (Self, Call_P, True);
                  return 0;
               end if;
               exit;
            end if;
         end loop;
         while Call_P.State = EC_ACCEPTED loop
            Pir_Os_Cond_Wait (T.Cv, T.Mtx);
         end loop;
      else
         while Call_P.State = EC_WAITING or else Call_P.State = EC_ACCEPTED loop
            Pir_Os_Cond_Wait (T.Cv, T.Mtx);
         end loop;
      end if;

      Final_State := Call_P.State;
      Exc         := Call_P.Raised_Exc;
      Unlock_Task (T);

      Entry_Call_Finish_Waiter (Self, Call_P, True);

      if Final_State = EC_CANCELLED then
         return 0;
      end if;
      if Final_State = EC_TASKING_ERROR then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;
      if Exc /= 0 then
         Ada_Pir_Raise_Tag (Exc);
      end if;
      return 1;
   end Entry_Call_Common;

   procedure Entry_Call
     (Target_Ptr : Long_Integer; Entry_Idx : Integer; Params : Long_Integer)
   is
      Dummy : Integer;
   begin
      Dummy := Entry_Call_Common (Target_Ptr, Entry_Idx, Params, EC_MODE_BLOCKING, 0);
   end Entry_Call;

   function Entry_Call_Cond
     (Target_Ptr : Long_Integer; Entry_Idx : Integer; Params : Long_Integer)
      return Boolean
   is
   begin
      return Entry_Call_Common (Target_Ptr, Entry_Idx, Params, EC_MODE_COND, 0) /= 0;
   end Entry_Call_Cond;

   function Entry_Call_Timed
     (Target_Ptr : Long_Integer; Entry_Idx : Integer;
      Params : Long_Integer; Delay_Val : Long_Integer) return Boolean
   is
   begin
      return Entry_Call_Common (Target_Ptr, Entry_Idx, Params, EC_MODE_TIMED, Delay_Val) /= 0;
   end Entry_Call_Timed;

   -- =========================================================================
   -- Accept & Selective Wait (LRM 9.5, 9.7.1)
   -- =========================================================================

   procedure Rendezvous_Inherit_Priority_Locked (T : Task_Ref; C : Call_Ref) is
      Caller_Prio : constant Integer := C.Caller_Prio;
      Tok         : Long_Integer;
   begin
      C.Saved_Has_Prio := T.Has_Priority;
      C.Saved_Prio     := T.Priority;
      C.Prio_Boosted   := False;
      C.Prio_Token     := 0;
      if Caller_Prio >= 0 and then (not T.Has_Priority or else Caller_Prio > T.Priority) then
         Tok := Pir_Os_Thread_Prio_Push (Caller_Prio);
         if Tok /= 0 then
            C.Prio_Boosted := True;
            C.Prio_Token   := Tok;
         end if;
         T.Has_Priority := True;
         T.Priority     := Caller_Prio;
      end if;
   end Rendezvous_Inherit_Priority_Locked;

   function Accept_Activate_Call_Locked
     (T : Task_Ref; Entry_Idx : Integer;
      Params_Out : Long_Integer; Call_Out : Long_Integer) return Call_Ref
   is
      C : constant Call_Ref := Dequeue_Call_Locked (T, Entry_Idx);
   begin
      if C /= null then
         C.State        := EC_ACCEPTED;
         C.Prev_Active  := T.Active_Calls;
         T.Active_Calls := C;
         Rendezvous_Inherit_Priority_Locked (T, C);
         if Params_Out /= 0 then
            Addr_To_I64 (Params_Out).all := C.Params;
         end if;
         if Call_Out /= 0 then
            Addr_To_I64 (Call_Out).all := Call_To_Addr (C);
         end if;
      end if;
      return C;
   end Accept_Activate_Call_Locked;

   function Accept_Begin
     (Self_Ptr : Long_Integer; Entry_Idx : Integer; Params_Out : Long_Integer)
      return Long_Integer
   is
      T : Task_Ref := Addr_To_Task (Self_Ptr);
      Q : Queue_Ref;
      C : Call_Ref;
   begin
      if T = null then
         T := Current_Task;
      end if;
      if T = null or else Entry_Idx < 0 or else Entry_Idx >= T.Num_Entries then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;

      Q := Entry_Q (T, Entry_Idx);
      Lock_Task (T);
      Set_Open_Accept (T, Entry_Idx, True);
      while Q.Count = 0 and then not Is_Aborted (T) loop
         Pir_Os_Cond_Wait (T.Cv, T.Mtx);
      end loop;
      Set_Open_Accept (T, Entry_Idx, False);
      if Is_Aborted (T) then
         Unlock_Task (T);
         Abort_Exit_Self (T);
      end if;
      C := Accept_Activate_Call_Locked (T, Entry_Idx, Params_Out, 0);
      Unlock_Task (T);
      return Call_To_Addr (C);
   end Accept_Begin;

   procedure Accept_End
     (Self_Ptr : Long_Integer; Call_Ptr : Long_Integer; Raised_Exc : Long_Integer)
   is
      T     : Task_Ref := Addr_To_Task (Self_Ptr);
      C     : constant Call_Ref := Addr_To_Call (Call_Ptr);
      Prev  : Call_Ref := null;
      Cur   : Call_Ref;
      Found : Boolean := False;
      Ab    : Boolean;
   begin
      if T = null then
         T := Current_Task;
      end if;
      if T = null or else C = null then
         return;
      end if;
      Lock_Task (T);

      Cur := T.Active_Calls;
      while Cur /= null loop
         if Cur = C then
            if Prev = null then
               T.Active_Calls := C.Prev_Active;
            else
               Prev.Prev_Active := C.Prev_Active;
            end if;
            Found := True;
            exit;
         end if;
         Prev := Cur;
         Cur  := Cur.Prev_Active;
      end loop;

      Ab := Is_Aborted (T);
      if Found then
         T.Has_Priority := C.Saved_Has_Prio;
         T.Priority     := C.Saved_Prio;
         if C.Prio_Boosted then
            Pir_Os_Thread_Prio_Pop (C.Prio_Token);
         end if;
         C.Prev_Active := null;
         if Ab and then Raised_Exc = 0 then
            C.Raised_Exc := 0;
            C.State      := EC_TASKING_ERROR;
         else
            C.Raised_Exc := Raised_Exc;
            C.State      := EC_DONE;
         end if;
         Entry_Call_Release (C);
      end if;
      Pir_Os_Cond_Broadcast (T.Cv);
      Unlock_Task (T);

      if Ab and then T = Current_Task then
         Abort_Exit_Self (T);
      end if;
   end Accept_End;

   function Find_Ready_Accept_Alt
     (T : Task_Ref; N_Alts : Integer;
      Alt_Kinds : Long_Integer; Entry_Indices : Long_Integer) return Integer
   is
      Eidx : Integer;
   begin
      if Entry_Indices = 0 then
         return -1;
      end if;
      for I in Integer range 0 .. N_Alts - 1 loop
         if Load_I32_At (Alt_Kinds, I) = ALT_ACCEPT then
            Eidx := Load_I32_At (Entry_Indices, I);
            if Eidx >= 0 and then Eidx < T.Num_Entries
              and then Entry_Q (T, Eidx).Count > 0
            then
               return I;
            end if;
         end if;
      end loop;
      return -1;
   end Find_Ready_Accept_Alt;

   function Select_Wait
     (Self_Ptr : Long_Integer; N_Alts : Integer;
      Alt_Kinds : Long_Integer; Entry_Indices : Long_Integer;
      Delays_Ns : Long_Integer; Has_Else : Integer;
      Params_Out : Long_Integer; Call_Out : Long_Integer) return Integer
   is
      T                  : Task_Ref := Addr_To_Task (Self_Ptr);
      Has_Open           : Boolean := False;
      Has_Open_Delay     : Boolean := False;
      Best_Delay_Alt     : Integer := -1;
      Best_Delay_Ns      : Long_Integer := 0;
      Has_Open_Terminate : Boolean := False;
      Kind               : Integer;
      Dval               : Long_Integer;
      Eidx               : Integer;
      Dummy_C            : Call_Ref;
      End_Mono           : Long_Integer := 0;
      M                  : Master_Ref;
      Chosen             : Integer := -2;
      Was_Aborted        : Boolean := False;
      Found              : Integer;
      Rem_Ns             : Long_Integer;
      Rc                 : Integer;
      Cancelled_Any_Cond : Boolean := False;
      Cur                : Call_Ref;
      Nxt                : Call_Ref;
   begin
      if T = null then
         T := Current_Task;
      end if;
      if T = null or else N_Alts < 0 or else (N_Alts > 0 and then Alt_Kinds = 0) then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;

      if Is_Aborted (T) then
         Abort_Exit_Self (T);
      end if;

      for I in Integer range 0 .. N_Alts - 1 loop
         Kind := Load_I32_At (Alt_Kinds, I);
         if Kind = ALT_ACCEPT then
            Has_Open := True;
         elsif Kind = ALT_DELAY then
            if Delays_Ns = 0 then
               Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
            end if;
            Has_Open := True;
            Dval := Load_I64_At (Delays_Ns, I);
            if not Has_Open_Delay or else Dval < Best_Delay_Ns then
               Has_Open_Delay := True;
               Best_Delay_Ns  := Dval;
               Best_Delay_Alt := I;
            end if;
         elsif Kind = ALT_TERMINATE then
            Has_Open           := True;
            Has_Open_Terminate := True;
         end if;
      end loop;

      if not Has_Open and then Has_Else = 0 then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;

      Lock_Task (T);
      if Is_Aborted (T) then
         Unlock_Task (T);
         Abort_Exit_Self (T);
      end if;

      -- 1. Check for any immediately ready open accept
      Found := Find_Ready_Accept_Alt (T, N_Alts, Alt_Kinds, Entry_Indices);
      if Found >= 0 then
         Dummy_C := Accept_Activate_Call_Locked
           (T, Load_I32_At (Entry_Indices, Found), Params_Out, Call_Out);
         Unlock_Task (T);
         return Found;
      end if;

      -- 2. Else branch
      if Has_Else /= 0 then
         Unlock_Task (T);
         return -1;
      end if;

      -- 3. Immediate zero/negative delay
      if Has_Open_Delay and then Best_Delay_Ns <= 0 then
         Unlock_Task (T);
         return Best_Delay_Alt;
      end if;

      -- 4. Mark all open accept entries
      for I in Integer range 0 .. N_Alts - 1 loop
         if Load_I32_At (Alt_Kinds, I) = ALT_ACCEPT and then Entry_Indices /= 0 then
            Eidx := Load_I32_At (Entry_Indices, I);
            if Eidx >= 0 and then Eidx < T.Num_Entries then
               Set_Open_Accept (T, Eidx, True);
            end if;
         end if;
      end loop;

      if Has_Open_Delay then
         End_Mono := Pir_Os_Clock_Mono_Ns + Clamp_Delay_Ns (Best_Delay_Ns);
      end if;

      M := T.Master;
      if Has_Open_Terminate and then M /= null then
         T.Wait_Terminate := True;
         Unlock_Task (T);
         Trigger_Quiescence_Check (M);
         Lock_Task (T);
      end if;

      loop
         if Is_Aborted (T) then
            Was_Aborted := True;
            Chosen      := -2;
            exit;
         end if;
         if Has_Open_Terminate and then T.Term_Committed then
            Chosen := -2;
            exit;
         end if;
         Found := Find_Ready_Accept_Alt (T, N_Alts, Alt_Kinds, Entry_Indices);
         if Found >= 0 then
            Dummy_C := Accept_Activate_Call_Locked
              (T, Load_I32_At (Entry_Indices, Found), Params_Out, Call_Out);
            Chosen := Found;
            exit;
         end if;
         if Has_Open_Delay then
            Rem_Ns := End_Mono - Pir_Os_Clock_Mono_Ns;
            if Rem_Ns <= 0 then
               Chosen := Best_Delay_Alt;
               exit;
            end if;
            Rc := Pir_Os_Cond_Timedwait_Ns (T.Cv, T.Mtx, Rem_Ns);
            if Rc /= PIR_OK and then Rc /= PIR_ERR_TIMEDOUT and then Rc /= PIR_ERR_INTR then
               Chosen := Best_Delay_Alt;
               exit;
            end if;
         else
            Pir_Os_Cond_Wait (T.Cv, T.Mtx);
         end if;
      end loop;

      for I in Integer range 0 .. N_Alts - 1 loop
         if Load_I32_At (Alt_Kinds, I) = ALT_ACCEPT and then Entry_Indices /= 0 then
            Eidx := Load_I32_At (Entry_Indices, I);
            if Eidx >= 0 and then Eidx < T.Num_Entries then
               Set_Open_Accept (T, Eidx, False);
               Cur := Entry_Q (T, Eidx).Head;
               while Cur /= null loop
                  Nxt := Cur.Next;
                  if Cur.Is_Cond and then Cur.State = EC_WAITING then
                     if Unlink_Call_Locked (T, Eidx, Cur) then
                        Cur.State := EC_CANCELLED;
                        Entry_Call_Release (Cur);
                        Cancelled_Any_Cond := True;
                     end if;
                  end if;
                  Cur := Nxt;
               end loop;
            end if;
         end if;
      end loop;
      if Cancelled_Any_Cond then
         Pir_Os_Cond_Broadcast (T.Cv);
      end if;

      if Has_Open_Terminate and then T.Wait_Terminate then
         T.Wait_Terminate := False;
      end if;
      Unlock_Task (T);

      if Was_Aborted then
         Abort_Exit_Self (T);
      end if;
      return Chosen;
   end Select_Wait;

end Ada_Rt_Task;
