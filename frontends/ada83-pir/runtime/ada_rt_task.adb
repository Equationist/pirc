-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 Chapter 9 Tasking Runtime Implementation (replaces ada_task.c).

with Ada_Rt_Sys;  use Ada_Rt_Sys;
with Ada_Rt_Core;

package body Ada_Rt_Task is

   -- =========================================================================
   -- Constants & Heap Struct Layouts (all untyped named numbers -> zero elab)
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

   -- AdaEntryCall field byte offsets (72 bytes)
   EC_ENTRY_IDX      : constant := 0;
   EC_STATE          : constant := 4;
   EC_IS_COND        : constant := 8;
   EC_REFCNT         : constant := 12;
   EC_CALLER_PRIO    : constant := 16;
   EC_SAVED_HAS_PRIO : constant := 20;
   EC_SAVED_PRIO     : constant := 24;
   EC_PRIO_BOOSTED   : constant := 28;
   EC_PARAMS         : constant := 32;
   EC_PRIO_TOKEN     : constant := 40;
   EC_RAISED_EXC     : constant := 48;
   EC_NEXT           : constant := 56;
   EC_PREV_ACTIVE    : constant := 64;
   EC_SIZE           : constant := 72;

   -- AdaEntryQueue field byte offsets (24 bytes)
   EQ_HEAD  : constant := 0;
   EQ_TAIL  : constant := 8;
   EQ_COUNT : constant := 16;
   EQ_SIZE  : constant := 24;

   -- AdaTask field byte offsets (192 bytes)
   T_THREAD         : constant := 0;
   T_MTX            : constant := 8;
   T_CV             : constant := 16;
   T_THREAD_STARTED : constant := 24;
   T_REFCNT         : constant := 28;
   T_STATE          : constant := 32;
   T_ACTIVATING     : constant := 36;
   T_IS_CALLABLE    : constant := 40;
   T_IS_TERMINATED  : constant := 44;
   T_ABORTED        : constant := 48;
   T_IS_ALLOC_TASK  : constant := 52;
   T_WAIT_TERMINATE : constant := 56;
   T_TERM_COMMITTED : constant := 60;
   T_HAS_PRIORITY   : constant := 64;
   T_PRIORITY       : constant := 68;
   T_STACK_SIZE     : constant := 72;
   T_BODY_ELAB_FLAG : constant := 80;
   T_GROUP_ID       : constant := 88;
   T_ACT_GROUP      : constant := 96;
   T_BODY_FN        : constant := 104;
   T_ENV            : constant := 112;
   T_NUM_ENTRIES    : constant := 120;
   T_WAITING_ENTRY  : constant := 124;
   T_ENTRIES        : constant := 128;
   T_OPEN_ACCEPT    : constant := 136;
   T_ACTIVE_CALLS   : constant := 144;
   T_MASTER         : constant := 152;
   T_NEXT_IN_MASTER : constant := 160;
   T_CHILD_MASTERS  : constant := 168;
   T_WAITING_CALLEE : constant := 176;
   T_WAITING_CALL   : constant := 184;
   T_SIZE           : constant := 192;

   -- AdaMaster field byte offsets (48 bytes)
   M_MTX          : constant := 0;
   M_CV           : constant := 8;
   M_TASKS        : constant := 16;
   M_OWNER_TASK   : constant := 24;
   M_NEXT_CHILD   : constant := 32;
   M_ACTIVE_COUNT : constant := 40;
   M_COMPLETED    : constant := 44;
   M_SIZE         : constant := 48;

   -- AdaActGroup offsets (stored in stack Act_Group_Buf)
   AG_PENDING : constant := 0;
   AG_ERRORS  : constant := 4;

   -- =========================================================================
   -- Types & Zero-Initialized BSS Globals (all basic decls before bodies!)
   -- =========================================================================

   type Act_Group_Buf is array (Integer range 0 .. 1) of Integer;
   type Ptr_Stack_64 is array (Integer range 0 .. 63) of Long_Integer;

   type Quiesce_Locks is record
      Masters     : Long_Integer;
      N_Masters   : Integer;
      Cap_Masters : Integer;
      Tasks       : Long_Integer;
      N_Tasks     : Integer;
      Cap_Tasks   : Integer;
   end record;

   -- Stored as (prio + 1) so .bss zero means -1 (unset)
   G_Main_Prio_P1       : Integer;
   G_Next_Alloc_Gid_Off : Long_Integer;

   G_Global_Master_Ptr  : Long_Integer;
   G_Global_Master_Once : Integer;

   G_Quiesce_Mtx        : Long_Integer;
   G_Quiesce_Once       : Integer;

   -- =========================================================================
   -- Forward Declarations
   -- =========================================================================

   procedure Cancel_All_Queued_Calls (T : Long_Integer);
   function Unlink_Call_Locked
     (T : Long_Integer; Entry_Idx : Integer; Target : Long_Integer) return Boolean;
   procedure Ada_Task_Abort_Impl
     (T : Long_Integer; Self_Aborted : in out Boolean);

   -- =========================================================================
   -- Tiny Field / Lazy-Init Helpers
   -- =========================================================================

   function Entry_Q_Addr (T : Long_Integer; Idx : Integer) return Long_Integer is
   begin
      return Ada_Pir_Load_I64 (T + T_ENTRIES) + Long_Integer (Idx) * EQ_SIZE;
   end Entry_Q_Addr;

   function Get_Quiesce_Mtx return Long_Integer is
      St : Integer;
   begin
      if Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Quiesce_Once'Address)) = 2 then
         return G_Quiesce_Mtx;
      end if;
      St := Ada_Pir_Atomic_Cas_I32 (Long_Integer (G_Quiesce_Once'Address), 0, 1);
      if St /= 0 then
         G_Quiesce_Mtx := Pir_Os_Mutex_New (0);
         if G_Quiesce_Mtx = 0 then
            Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Quiesce_Once'Address), 0);
            Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
         end if;
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Quiesce_Once'Address), 2);
      else
         while Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Quiesce_Once'Address)) /= 2 loop
            Pir_Os_Thread_Yield;
         end loop;
      end if;
      return G_Quiesce_Mtx;
   end Get_Quiesce_Mtx;

   procedure Init_Master_Fields (M : Long_Integer) is
      Mtx : Long_Integer;
      Cv  : Long_Integer;
   begin
      Ada_Pir_Memset (M, 0, M_SIZE);
      Mtx := Pir_Os_Mutex_New (0);
      Cv  := Pir_Os_Cond_New;
      if Mtx = 0 or else Cv = 0 then
         Pir_Os_Mutex_Free (Mtx);
         Pir_Os_Cond_Free (Cv);
         Pir_Os_Free (M);
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      Ada_Pir_Store_I64 (M + M_MTX, Mtx);
      Ada_Pir_Store_I64 (M + M_CV, Cv);
   end Init_Master_Fields;

   function Global_Master return Long_Integer is
      St : Integer;
      M  : Long_Integer;
   begin
      if Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Global_Master_Once'Address)) = 2 then
         return G_Global_Master_Ptr;
      end if;
      St := Ada_Pir_Atomic_Cas_I32 (Long_Integer (G_Global_Master_Once'Address), 0, 1);
      if St /= 0 then
         M := Pir_Os_Calloc (1, M_SIZE);
         if M = 0 then
            Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Global_Master_Once'Address), 0);
            Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
         end if;
         Init_Master_Fields (M);
         G_Global_Master_Ptr := M;
         Ada_Pir_Atomic_Store_I32 (Long_Integer (G_Global_Master_Once'Address), 2);
      else
         while Ada_Pir_Atomic_Load_I32 (Long_Integer (G_Global_Master_Once'Address)) /= 2 loop
            Pir_Os_Thread_Yield;
         end loop;
      end if;
      return G_Global_Master_Ptr;
   end Global_Master;

   function Current_Caller_Priority return Integer is
      Self : Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      Mtx  : Long_Integer;
      P    : Integer;
   begin
      if Self /= 0 then
         Mtx := Ada_Pir_Load_I64 (Self + T_MTX);
         Pir_Os_Mutex_Lock (Mtx);
         if Ada_Pir_Load_I32 (Self + T_HAS_PRIORITY) /= 0 then
            P := Ada_Pir_Load_I32 (Self + T_PRIORITY);
         else
            P := -1;
         end if;
         Pir_Os_Mutex_Unlock (Mtx);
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
      M : Long_Integer := Ada_Pir_Tls_Get (TLS_ACTIVE_MASTER);
   begin
      if M /= 0 then
         return M;
      end if;
      return Global_Master;
   end Get_Active_Master;

   function Set_Active_Master (M : Long_Integer) return Long_Integer is
      Prev : Long_Integer := Ada_Pir_Tls_Get (TLS_ACTIVE_MASTER);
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
   -- Reference Counting for AdaEntryCall & AdaTask
   -- =========================================================================

   function Entry_Call_Alloc
     (Entry_Idx : Integer; Params : Long_Integer; Is_Cond : Integer)
      return Long_Integer
   is
      C : Long_Integer := Pir_Os_Calloc (1, EC_SIZE);
   begin
      if C = 0 then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      Ada_Pir_Store_I32 (C + EC_ENTRY_IDX, Entry_Idx);
      Ada_Pir_Store_I64 (C + EC_PARAMS, Params);
      Ada_Pir_Store_I32 (C + EC_STATE, EC_WAITING);
      Ada_Pir_Store_I32 (C + EC_IS_COND, Is_Cond);
      Ada_Pir_Store_I32 (C + EC_REFCNT, 1);
      Ada_Pir_Store_I32 (C + EC_CALLER_PRIO, Current_Caller_Priority);
      return C;
   end Entry_Call_Alloc;

   procedure Entry_Call_Retain (C : Long_Integer) is
      Dummy : Integer;
   begin
      if C /= 0 then
         Dummy := Ada_Pir_Atomic_Add_I32 (C + EC_REFCNT, 1);
      end if;
   end Entry_Call_Retain;

   procedure Entry_Call_Release (C : Long_Integer) is
      Rem_C : Integer;
   begin
      if C /= 0 then
         Rem_C := Ada_Pir_Atomic_Sub_I32 (C + EC_REFCNT, 1);
         if Rem_C = 0 then
            Pir_Os_Free (C);
         end if;
      end if;
   end Entry_Call_Release;

   procedure Task_Retain (T : Long_Integer) is
      Dummy : Integer;
   begin
      if T /= 0 then
         Dummy := Ada_Pir_Atomic_Add_I32 (T + T_REFCNT, 1);
      end if;
   end Task_Retain;

   procedure Task_Release (T : Long_Integer) is
      Rem_T : Integer;
   begin
      if T /= 0 then
         Rem_T := Ada_Pir_Atomic_Sub_I32 (T + T_REFCNT, 1);
         if Rem_T = 0 then
            Pir_Os_Mutex_Free (Ada_Pir_Load_I64 (T + T_MTX));
            Pir_Os_Cond_Free (Ada_Pir_Load_I64 (T + T_CV));
            Pir_Os_Free (Ada_Pir_Load_I64 (T + T_ENTRIES));
            Pir_Os_Free (Ada_Pir_Load_I64 (T + T_OPEN_ACCEPT));
            Pir_Os_Free (T);
         end if;
      end if;
   end Task_Release;

   -- =========================================================================
   -- Dynamic Pointer Array Helper & Task Snapshotting
   -- =========================================================================

   procedure Ptr_Buf_Grow
     (Buf       : in out Long_Integer;
      Stack_Buf : Long_Integer;
      Count     : Integer;
      Cap_Io    : in out Integer;
      Ok        : out Boolean)
   is
      Ncap : Integer;
      Nb   : Long_Integer;
   begin
      if Count < Cap_Io then
         Ok := True;
         return;
      end if;
      if Cap_Io > INT_MAX_HALF then
         Ok := False;
         return;
      end if;
      Ncap := Cap_Io * 2;
      if Buf = Stack_Buf then
         Nb := Pir_Os_Alloc (Long_Integer (Ncap) * 8);
      else
         Nb := Pir_Os_Realloc (Buf, Long_Integer (Ncap) * 8);
      end if;
      if Nb = 0 then
         Ok := False;
         return;
      end if;
      if Buf = Stack_Buf then
         Ada_Pir_Memcpy (Nb, Stack_Buf, Long_Integer (Count) * 8);
      end if;
      Buf := Nb;
      Cap_Io := Ncap;
      Ok := True;
   end Ptr_Buf_Grow;

   procedure Snapshot_Master_Tasks
     (Cm        : Long_Integer;
      Exclude   : Long_Integer;
      Deps      : in out Long_Integer;
      N_Deps    : in out Integer;
      Cap_Deps  : in out Integer;
      Stack_Buf : Long_Integer)
   is
      Mtx : Long_Integer := Ada_Pir_Load_I64 (Cm + M_MTX);
      Dt  : Long_Integer;
      Ok  : Boolean;
   begin
      Pir_Os_Mutex_Lock (Mtx);
      Dt := Ada_Pir_Load_I64 (Cm + M_TASKS);
      while Dt /= 0 loop
         if Dt /= Exclude then
            Ptr_Buf_Grow (Deps, Stack_Buf, N_Deps, Cap_Deps, Ok);
            if Ok then
               Task_Retain (Dt);
               Ada_Pir_Store_I64 (Deps + Long_Integer (N_Deps) * 8, Dt);
               N_Deps := N_Deps + 1;
            end if;
         end if;
         Dt := Ada_Pir_Load_I64 (Dt + T_NEXT_IN_MASTER);
      end loop;
      Pir_Os_Mutex_Unlock (Mtx);
   end Snapshot_Master_Tasks;

   -- =========================================================================
   -- Call Cancellation & Activation Accounting
   -- =========================================================================

   procedure Cancel_Queued_Calls_Only (T : Long_Integer) is
      Nent : Integer := Ada_Pir_Load_I32 (T + T_NUM_ENTRIES);
      Q    : Long_Integer;
      C    : Long_Integer;
      Nxt  : Long_Integer;
   begin
      for I in Integer range 0 .. Nent - 1 loop
         Q := Entry_Q_Addr (T, I);
         C := Ada_Pir_Load_I64 (Q + EQ_HEAD);
         while C /= 0 loop
            Nxt := Ada_Pir_Load_I64 (C + EC_NEXT);
            Ada_Pir_Store_I64 (C + EC_NEXT, 0);
            Ada_Pir_Store_I32 (C + EC_STATE, EC_TASKING_ERROR);
            Entry_Call_Release (C);
            C := Nxt;
         end loop;
         Ada_Pir_Store_I64 (Q + EQ_HEAD, 0);
         Ada_Pir_Store_I64 (Q + EQ_TAIL, 0);
         Ada_Pir_Store_I32 (Q + EQ_COUNT, 0);
      end loop;
      Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (T + T_CV));
   end Cancel_Queued_Calls_Only;

   procedure Cancel_Active_Calls_Only (T : Long_Integer) is
      Ac   : Long_Integer := Ada_Pir_Load_I64 (T + T_ACTIVE_CALLS);
      Prev : Long_Integer;
   begin
      while Ac /= 0 loop
         Prev := Ada_Pir_Load_I64 (Ac + EC_PREV_ACTIVE);
         Ada_Pir_Store_I64 (Ac + EC_PREV_ACTIVE, 0);
         if Ada_Pir_Load_I32 (Ac + EC_STATE) = EC_ACCEPTED then
            Ada_Pir_Store_I32 (Ac + EC_STATE, EC_TASKING_ERROR);
         end if;
         Entry_Call_Release (Ac);
         Ac := Prev;
      end loop;
      Ada_Pir_Store_I64 (T + T_ACTIVE_CALLS, 0);
      Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (T + T_CV));
   end Cancel_Active_Calls_Only;

   procedure Cancel_All_Queued_Calls (T : Long_Integer) is
   begin
      Cancel_Queued_Calls_Only (T);
      Cancel_Active_Calls_Only (T);
   end Cancel_All_Queued_Calls;

   procedure Terminate_Unactivated_Task_Locked (M : Long_Integer; T : Long_Integer) is
      Ac : Integer;
   begin
      Ada_Pir_Store_I32 (T + T_STATE, TS_TERMINATED);
      Ada_Pir_Store_I32 (T + T_IS_CALLABLE, 0);
      Ada_Pir_Store_I32 (T + T_IS_TERMINATED, 1);
      Cancel_All_Queued_Calls (T);
      if M /= 0 then
         Ac := Ada_Pir_Load_I32 (M + M_ACTIVE_COUNT);
         if Ac > 0 then
            Ada_Pir_Store_I32 (M + M_ACTIVE_COUNT, Ac - 1);
         end if;
      end if;
   end Terminate_Unactivated_Task_Locked;

   procedure Task_Account_Activation_Locked
     (M : Long_Integer; T : Long_Integer; Failed : Boolean)
   is
      Grp : Long_Integer := Ada_Pir_Load_I64 (T + T_ACT_GROUP);
   begin
      if Grp /= 0 then
         Ada_Pir_Store_I32 (Grp + AG_PENDING, Ada_Pir_Load_I32 (Grp + AG_PENDING) - 1);
         if Failed then
            Ada_Pir_Store_I32 (Grp + AG_ERRORS, Ada_Pir_Load_I32 (Grp + AG_ERRORS) + 1);
         end if;
         Ada_Pir_Store_I64 (T + T_ACT_GROUP, 0);
      end if;
      Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (M + M_CV));
   end Task_Account_Activation_Locked;

   function Spawn_Task_Thread (T : Long_Integer) return Boolean is
      Stk  : Long_Integer := Ada_Pir_Load_I64 (T + T_STACK_SIZE);
      Prio : Integer := -1;
      Thr  : Long_Integer;
   begin
      if Ada_Pir_Load_I32 (T + T_HAS_PRIORITY) /= 0 then
         Prio := Ada_Pir_Load_I32 (T + T_PRIORITY);
      end if;
      Thr := Pir_Os_Thread_Spawn (Long_Integer (Task_Thread_Trampoline'Address), T, Stk, Prio);
      if Thr = 0 then
         return False;
      end if;
      Ada_Pir_Store_I64 (T + T_THREAD, Thr);
      return True;
   end Spawn_Task_Thread;

   -- =========================================================================
   -- Lock-All-Then-Commit Distributed Quiescence / Termination (LRM 9.4)
   -- =========================================================================

   function Task_Has_Pending_Open_Accept_Locked (T : Long_Integer) return Boolean is
      Nent : Integer := Ada_Pir_Load_I32 (T + T_NUM_ENTRIES);
      Oa   : Long_Integer := Ada_Pir_Load_I64 (T + T_OPEN_ACCEPT);
      Q    : Long_Integer;
   begin
      for E in Integer range 0 .. Nent - 1 loop
         if Ada_Pir_Load_U8 (Oa + Long_Integer (E)) /= 0 then
            Q := Entry_Q_Addr (T, E);
            if Ada_Pir_Load_I32 (Q + EQ_COUNT) > 0 then
               return True;
            end if;
         end if;
      end loop;
      return False;
   end Task_Has_Pending_Open_Accept_Locked;

   procedure Ql_Init (Ql : out Quiesce_Locks) is
   begin
      Ql.Masters := 0;
      Ql.N_Masters := 0;
      Ql.Cap_Masters := 0;
      Ql.Tasks := 0;
      Ql.N_Tasks := 0;
      Ql.Cap_Tasks := 0;
   end Ql_Init;

   procedure Ql_Push_Master
     (Ql : in out Quiesce_Locks; M : Long_Integer; Ok : out Boolean)
   is
      Ncap : Integer;
      Nm   : Long_Integer;
   begin
      if Ql.N_Masters >= Ql.Cap_Masters then
         if Ql.Cap_Masters > 0 then
            Ncap := Ql.Cap_Masters * 2;
         else
            Ncap := 32;
         end if;
         Nm := Pir_Os_Realloc (Ql.Masters, Long_Integer (Ncap) * 8);
         if Nm = 0 then
            Ok := False;
            return;
         end if;
         Ql.Masters := Nm;
         Ql.Cap_Masters := Ncap;
      end if;
      Ada_Pir_Store_I64 (Ql.Masters + Long_Integer (Ql.N_Masters) * 8, M);
      Ql.N_Masters := Ql.N_Masters + 1;
      Ok := True;
   end Ql_Push_Master;

   procedure Ql_Push_Task
     (Ql : in out Quiesce_Locks; T : Long_Integer; Ok : out Boolean)
   is
      Ncap : Integer;
      Nt   : Long_Integer;
   begin
      if Ql.N_Tasks >= Ql.Cap_Tasks then
         if Ql.Cap_Tasks > 0 then
            Ncap := Ql.Cap_Tasks * 2;
         else
            Ncap := 64;
         end if;
         Nt := Pir_Os_Realloc (Ql.Tasks, Long_Integer (Ncap) * 8);
         if Nt = 0 then
            Ok := False;
            return;
         end if;
         Ql.Tasks := Nt;
         Ql.Cap_Tasks := Ncap;
      end if;
      Ada_Pir_Store_I64 (Ql.Tasks + Long_Integer (Ql.N_Tasks) * 8, T);
      Ql.N_Tasks := Ql.N_Tasks + 1;
      Ok := True;
   end Ql_Push_Task;

   procedure Ql_Unlock_All (Ql : in out Quiesce_Locks) is
      I : Integer;
      P : Long_Integer;
   begin
      I := Ql.N_Tasks - 1;
      while I >= 0 loop
         P := Ada_Pir_Load_I64 (Ql.Tasks + Long_Integer (I) * 8);
         Pir_Os_Mutex_Unlock (Ada_Pir_Load_I64 (P + T_MTX));
         I := I - 1;
      end loop;
      I := Ql.N_Masters - 1;
      while I >= 0 loop
         P := Ada_Pir_Load_I64 (Ql.Masters + Long_Integer (I) * 8);
         Pir_Os_Mutex_Unlock (Ada_Pir_Load_I64 (P + M_MTX));
         I := I - 1;
      end loop;
      Pir_Os_Free (Ql.Tasks);
      Pir_Os_Free (Ql.Masters);
      Ql.Tasks := 0;
      Ql.Masters := 0;
   end Ql_Unlock_All;

   procedure Master_Tree_Lock_And_Check
     (M                 : Long_Integer;
      Require_Completed : Boolean;
      Ql                : in out Quiesce_Locks;
      Ok                : out Boolean)
   is
      Mtx   : Long_Integer := Ada_Pir_Load_I64 (M + M_MTX);
      T     : Long_Integer;
      Tmtx  : Long_Integer;
      St    : Integer;
      Cm    : Long_Integer;
      Sub_Ok : Boolean;
   begin
      Pir_Os_Mutex_Lock (Mtx);
      Ql_Push_Master (Ql, M, Sub_Ok);
      if not Sub_Ok then
         Pir_Os_Mutex_Unlock (Mtx);
         Ok := False;
         return;
      end if;
      if Require_Completed and then Ada_Pir_Load_I32 (M + M_COMPLETED) = 0 then
         Ok := False;
         return;
      end if;
      T := Ada_Pir_Load_I64 (M + M_TASKS);
      while T /= 0 loop
         Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
         Pir_Os_Mutex_Lock (Tmtx);
         Ql_Push_Task (Ql, T, Sub_Ok);
         if not Sub_Ok then
            Pir_Os_Mutex_Unlock (Tmtx);
            Ok := False;
            return;
         end if;
         if Ada_Pir_Load_I32 (T + T_IS_TERMINATED) = 0 then
            St := Ada_Pir_Load_I32 (T + T_STATE);
            if ((Ada_Pir_Load_I32 (T + T_WAIT_TERMINATE) = 0
                 and then St /= TS_COMPLETED
                 and then St /= TS_ACTIVATION_FAILED)
                or else Task_Has_Pending_Open_Accept_Locked (T))
            then
               Ok := False;
               return;
            end if;
            Cm := Ada_Pir_Load_I64 (T + T_CHILD_MASTERS);
            while Cm /= 0 loop
               Master_Tree_Lock_And_Check (Cm, False, Ql, Sub_Ok);
               if not Sub_Ok then
                  Ok := False;
                  return;
               end if;
               Cm := Ada_Pir_Load_I64 (Cm + M_NEXT_CHILD);
            end loop;
         end if;
         T := Ada_Pir_Load_I64 (T + T_NEXT_IN_MASTER);
      end loop;
      Ok := True;
   end Master_Tree_Lock_And_Check;

   procedure Check_Quiescence_Tree_Under_Qmtx (Start : Long_Integer) is
      Chain_Stack : Ptr_Stack_64;
      Stack_Addr  : Long_Integer := Long_Integer (Chain_Stack'Address);
      Chain       : Long_Integer := Stack_Addr;
      Depth       : Integer := 0;
      Cap         : Integer := 64;
      Cur         : Long_Integer := Start;
      Own         : Long_Integer;
      Ok          : Boolean;
      I           : Integer;
      M           : Long_Integer;
      Ql          : Quiesce_Locks;
      Ti          : Integer;
      T           : Long_Integer;
   begin
      if Start = 0 then
         return;
      end if;
      while Cur /= 0 loop
         Ptr_Buf_Grow (Chain, Stack_Addr, Depth, Cap, Ok);
         if not Ok then
            exit;
         end if;
         Ada_Pir_Store_I64 (Chain + Long_Integer (Depth) * 8, Cur);
         Depth := Depth + 1;
         Own := Ada_Pir_Load_I64 (Cur + M_OWNER_TASK);
         if Own /= 0 then
            Cur := Ada_Pir_Load_I64 (Own + T_MASTER);
         else
            Cur := 0;
         end if;
      end loop;

      I := Depth - 1;
      while I >= 0 loop
         M := Ada_Pir_Load_I64 (Chain + Long_Integer (I) * 8);
         Ql_Init (Ql);
         Master_Tree_Lock_And_Check (M, True, Ql, Ok);
         if Ok and then Ada_Pir_Load_I32 (M + M_ACTIVE_COUNT) > 0 then
            Ti := 0;
            while Ti < Ql.N_Tasks loop
               T := Ada_Pir_Load_I64 (Ql.Tasks + Long_Integer (Ti) * 8);
               if Ada_Pir_Load_I32 (T + T_IS_TERMINATED) = 0
                 and then Ada_Pir_Load_I32 (T + T_WAIT_TERMINATE) /= 0
               then
                  Ada_Pir_Store_I32 (T + T_TERM_COMMITTED, 1);
                  Ada_Pir_Store_I32 (T + T_IS_CALLABLE, 0);
                  Cancel_Queued_Calls_Only (T);
                  Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (T + T_CV));
               end if;
               Ti := Ti + 1;
            end loop;
            Ql_Unlock_All (Ql);
            exit;
         end if;
         Ql_Unlock_All (Ql);
         I := I - 1;
      end loop;

      if Chain /= Stack_Addr then
         Pir_Os_Free (Chain);
      end if;
   end Check_Quiescence_Tree_Under_Qmtx;

   procedure Master_Decrement_Active_And_Quiesce
     (M : Long_Integer; T : Long_Integer; Account_Act : Boolean; Act_Failed : Boolean)
   is
      Qmtx         : Long_Integer;
      Mmtx         : Long_Integer;
      Ac           : Integer;
      Still_Active : Boolean;
      Has_Owner    : Boolean;
   begin
      if M = 0 then
         return;
      end if;
      Qmtx := Get_Quiesce_Mtx;
      Mmtx := Ada_Pir_Load_I64 (M + M_MTX);
      Pir_Os_Mutex_Lock (Qmtx);
      Pir_Os_Mutex_Lock (Mmtx);
      if Account_Act then
         Task_Account_Activation_Locked (M, T, Act_Failed);
      end if;
      Ac := Ada_Pir_Load_I32 (M + M_ACTIVE_COUNT);
      if Ac > 0 then
         Ac := Ac - 1;
         Ada_Pir_Store_I32 (M + M_ACTIVE_COUNT, Ac);
      end if;
      Still_Active := (Ac > 0);
      Has_Owner := (Ada_Pir_Load_I64 (M + M_OWNER_TASK) /= 0);
      Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (M + M_CV));
      Pir_Os_Mutex_Unlock (Mmtx);
      if Still_Active or else Has_Owner then
         Check_Quiescence_Tree_Under_Qmtx (M);
      end if;
      Pir_Os_Mutex_Unlock (Qmtx);
   end Master_Decrement_Active_And_Quiesce;

   -- =========================================================================
   -- Task Finish Cleanup, Abort Self Exit & Thread Trampoline
   -- =========================================================================

   procedure Task_Finish_Cleanup (Self : Long_Integer) is
      Mtx            : Long_Integer := Ada_Pir_Load_I64 (Self + T_MTX);
      St             : Integer;
      Was_Activating : Boolean;
      Was_Aborted    : Boolean;
   begin
      Pir_Os_Mutex_Lock (Mtx);
      St := Ada_Pir_Load_I32 (Self + T_STATE);
      Was_Activating := (Ada_Pir_Load_I32 (Self + T_ACTIVATING) /= 0)
        or else (St = TS_ACTIVATING) or else (St = TS_CREATED);
      Ada_Pir_Store_I32 (Self + T_ACTIVATING, 0);
      Was_Aborted := (Ada_Pir_Atomic_Load_I32 (Self + T_ABORTED) /= 0);
      Ada_Pir_Store_I32 (Self + T_IS_CALLABLE, 0);
      Ada_Pir_Store_I32 (Self + T_IS_TERMINATED, 1);
      Ada_Pir_Store_I32 (Self + T_STATE, TS_TERMINATED);
      Cancel_All_Queued_Calls (Self);
      Pir_Os_Mutex_Unlock (Mtx);

      Master_Decrement_Active_And_Quiesce
        (Ada_Pir_Load_I64 (Self + T_MASTER), Self, Was_Activating, Was_Aborted);
      Ada_Pir_Tls_Set (TLS_CURRENT_TASK, 0);
   end Task_Finish_Cleanup;

   procedure Abort_Exit_Self (Self : Long_Integer) is
      Alloc_Buf  : Long_Integer := Ada_Pir_Tls_Alloc_Buf;
      Sp         : Integer;
      Af_Master  : Long_Integer;
      Af_Gid     : Long_Integer;
      Mtx        : Long_Integer := Ada_Pir_Load_I64 (Self + T_MTX);
      Cm         : Long_Integer;
      Deps_Stack : Ptr_Stack_64;
      Stack_Addr : Long_Integer := Long_Integer (Deps_Stack'Address);
      Deps       : Long_Integer;
      N_Deps     : Integer;
      Cap_Deps   : Integer;
      Dummy_Self : Boolean;
      Dep_T      : Long_Integer;
      Stk        : Long_Integer;
   begin
      Sp := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
      while Sp > 0 loop
         Af_Master := Ada_Pir_Load_I64 (Alloc_Buf + Long_Integer (Sp - 1) * 16);
         Af_Gid := Ada_Pir_Load_I64 (Alloc_Buf + Long_Integer (Sp - 1) * 16 + 8);
         Master_Abort_Since (Af_Master, Af_Gid);
         Sp := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
      end loop;

      Pir_Os_Mutex_Lock (Mtx);
      Cancel_Active_Calls_Only (Self);
      Pir_Os_Mutex_Unlock (Mtx);
      Task_Completed (Self);

      loop
         Pir_Os_Mutex_Lock (Mtx);
         Cm := Ada_Pir_Load_I64 (Self + T_CHILD_MASTERS);
         Pir_Os_Mutex_Unlock (Mtx);
         if Cm = 0 then
            exit;
         end if;
         Deps := Stack_Addr;
         N_Deps := 0;
         Cap_Deps := 64;
         Snapshot_Master_Tasks (Cm, Self, Deps, N_Deps, Cap_Deps, Stack_Addr);
         Dummy_Self := False;
         for I in Integer range 0 .. N_Deps - 1 loop
            Dep_T := Ada_Pir_Load_I64 (Deps + Long_Integer (I) * 8);
            Ada_Task_Abort_Impl (Dep_T, Dummy_Self);
            Task_Release (Dep_T);
         end loop;
         if Deps /= Stack_Addr then
            Pir_Os_Free (Deps);
         end if;
         Master_Abort_Unactivated (Cm);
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
      Self : Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
   begin
      if Self /= 0 and then Ada_Pir_Atomic_Load_I32 (Self + T_ABORTED) /= 0 then
         Abort_Exit_Self (Self);
      end if;
   end Check_Abort;

   procedure Task_Thread_Trampoline (Arg : Long_Integer) is
      Self    : Long_Integer := Arg;
      Alt_Stk : Long_Integer;
      Body_Fn : Long_Integer;
      Env     : Long_Integer;
   begin
      Ada_Pir_Tls_Set (TLS_CURRENT_TASK, Self);
      Alt_Stk := Ada_Rt_Core.Install_Stack_Overflow_Handler;
      Ada_Pir_Tls_Set (TLS_TASK_ALT_STK, Alt_Stk);

      Body_Fn := Ada_Pir_Load_I64 (Self + T_BODY_FN);
      if Body_Fn /= 0 then
         Env := Ada_Pir_Load_I64 (Self + T_ENV);
         Ada_Pir_Call_Task_Body (Body_Fn, Env, Self);
      end if;

      Task_Finish_Cleanup (Self);
      Ada_Pir_Tls_Set (TLS_TASK_ALT_STK, 0);
      Ada_Rt_Core.Uninstall_Stack_Overflow_Handler (Alt_Stk);
   end Task_Thread_Trampoline;

   -- =========================================================================
   -- Master Management
   -- =========================================================================

   procedure Unlink_Child_Master (M : Long_Integer) is
      Owner : Long_Integer := Ada_Pir_Load_I64 (M + M_OWNER_TASK);
      Omtx  : Long_Integer;
      Prev  : Long_Integer := 0;
      Cur   : Long_Integer;
   begin
      if Owner = 0 then
         return;
      end if;
      Omtx := Ada_Pir_Load_I64 (Owner + T_MTX);
      Pir_Os_Mutex_Lock (Omtx);
      Cur := Ada_Pir_Load_I64 (Owner + T_CHILD_MASTERS);
      while Cur /= 0 loop
         if Cur = M then
            if Prev = 0 then
               Ada_Pir_Store_I64 (Owner + T_CHILD_MASTERS, Ada_Pir_Load_I64 (M + M_NEXT_CHILD));
            else
               Ada_Pir_Store_I64 (Prev + M_NEXT_CHILD, Ada_Pir_Load_I64 (M + M_NEXT_CHILD));
            end if;
            exit;
         end if;
         Prev := Cur;
         Cur := Ada_Pir_Load_I64 (Cur + M_NEXT_CHILD);
      end loop;
      Ada_Pir_Store_I64 (M + M_OWNER_TASK, 0);
      Ada_Pir_Store_I64 (M + M_NEXT_CHILD, 0);
      Pir_Os_Mutex_Unlock (Omtx);
   end Unlink_Child_Master;

   function Master_Enter return Long_Integer is
      M    : Long_Integer := Pir_Os_Calloc (1, M_SIZE);
      Self : Long_Integer;
      Smtx : Long_Integer;
   begin
      if M = 0 then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      Init_Master_Fields (M);
      Self := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      if Self /= 0 then
         Smtx := Ada_Pir_Load_I64 (Self + T_MTX);
         Pir_Os_Mutex_Lock (Smtx);
         Ada_Pir_Store_I64 (M + M_OWNER_TASK, Self);
         Ada_Pir_Store_I64 (M + M_NEXT_CHILD, Ada_Pir_Load_I64 (Self + T_CHILD_MASTERS));
         Ada_Pir_Store_I64 (Self + T_CHILD_MASTERS, M);
         Pir_Os_Mutex_Unlock (Smtx);
      end if;
      return M;
   end Master_Enter;

   procedure Task_Set_Elab_Flag (Task_Ptr : Long_Integer; Flag : Long_Integer) is
      Mtx : Long_Integer;
   begin
      if Task_Ptr = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Task_Ptr + T_MTX);
      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Store_I64 (Task_Ptr + T_BODY_ELAB_FLAG, Flag);
      Pir_Os_Mutex_Unlock (Mtx);
   end Task_Set_Elab_Flag;

   procedure Task_Set_Group (Task_Ptr : Long_Integer; Gid : Long_Integer) is
      Sp        : Integer;
      Alloc_Buf : Long_Integer;
      Mtx       : Long_Integer;
   begin
      if Task_Ptr = 0 then
         return;
      end if;
      Sp := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
      if Sp > 0 then
         Alloc_Buf := Ada_Pir_Tls_Alloc_Buf;
         if Ada_Pir_Load_I64 (Alloc_Buf + Long_Integer (Sp - 1) * 16)
              = Ada_Pir_Load_I64 (Task_Ptr + T_MASTER)
         then
            return;
         end if;
      end if;
      Mtx := Ada_Pir_Load_I64 (Task_Ptr + T_MTX);
      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Store_I64 (Task_Ptr + T_GROUP_ID, Gid);
      Pir_Os_Mutex_Unlock (Mtx);
   end Task_Set_Group;

   procedure Task_Set_Priority (Task_Ptr : Long_Integer; Prio : Integer) is
      Mtx : Long_Integer;
   begin
      if Task_Ptr = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Task_Ptr + T_MTX);
      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Store_I32 (Task_Ptr + T_HAS_PRIORITY, 1);
      Ada_Pir_Store_I32 (Task_Ptr + T_PRIORITY, Prio);
      Pir_Os_Mutex_Unlock (Mtx);
   end Task_Set_Priority;

   procedure Task_Set_Stack_Size (Task_Ptr : Long_Integer; Bytes : Long_Integer) is
      Mtx : Long_Integer;
   begin
      if Task_Ptr = 0 or else Bytes <= 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Task_Ptr + T_MTX);
      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Store_I64 (Task_Ptr + T_STACK_SIZE, Bytes);
      Pir_Os_Mutex_Unlock (Mtx);
   end Task_Set_Stack_Size;

   function Start_Task_Activation_Locked
     (M : Long_Integer; T : Long_Integer; Grp : Long_Integer; Owner_Aborted : Boolean)
      return Boolean
   is
   begin
      if Ada_Pir_Load_I32 (T + T_STATE) /= TS_CREATED then
         return False;
      end if;
      if Ada_Pir_Atomic_Load_I32 (T + T_ABORTED) /= 0 or else Owner_Aborted then
         Terminate_Unactivated_Task_Locked (M, T);
         return True;
      end if;
      Ada_Pir_Store_I32 (T + T_STATE, TS_ACTIVATING);
      Ada_Pir_Store_I32 (T + T_ACTIVATING, 1);
      Ada_Pir_Store_I64 (T + T_ACT_GROUP, Grp);
      Ada_Pir_Store_I32 (Grp + AG_PENDING, Ada_Pir_Load_I32 (Grp + AG_PENDING) + 1);
      Ada_Pir_Store_I32 (T + T_IS_CALLABLE, 1);
      Ada_Pir_Store_I32 (T + T_THREAD_STARTED, 1);
      if not Spawn_Task_Thread (T) then
         Ada_Pir_Store_I32 (T + T_THREAD_STARTED, 0);
         Ada_Pir_Store_I32 (T + T_ACTIVATING, 0);
         Ada_Pir_Store_I64 (T + T_ACT_GROUP, 0);
         Ada_Pir_Store_I32 (Grp + AG_PENDING, Ada_Pir_Load_I32 (Grp + AG_PENDING) - 1);
         Ada_Pir_Store_I32 (Grp + AG_ERRORS, Ada_Pir_Load_I32 (Grp + AG_ERRORS) + 1);
         Terminate_Unactivated_Task_Locked (M, T);
         return True;
      end if;
      return False;
   end Start_Task_Activation_Locked;

   procedure Wait_Activation_Group_And_Finish
     (M : Long_Integer; Grp : Long_Integer; Terminated_Any : Boolean)
   is
      Mmtx    : Long_Integer := Ada_Pir_Load_I64 (M + M_MTX);
      Mcv     : Long_Integer := Ada_Pir_Load_I64 (M + M_CV);
      Had_Err : Boolean;
      Qmtx    : Long_Integer;
   begin
      if Terminated_Any then
         Pir_Os_Cond_Broadcast (Mcv);
      end if;
      while Ada_Pir_Load_I32 (Grp + AG_PENDING) > 0 loop
         Pir_Os_Cond_Wait (Mcv, Mmtx);
      end loop;
      Had_Err := (Ada_Pir_Load_I32 (Grp + AG_ERRORS) > 0);
      Pir_Os_Mutex_Unlock (Mmtx);
      if Terminated_Any then
         Qmtx := Get_Quiesce_Mtx;
         Pir_Os_Mutex_Lock (Qmtx);
         Check_Quiescence_Tree_Under_Qmtx (M);
         Pir_Os_Mutex_Unlock (Qmtx);
      end if;
      Check_Abort;
      if Had_Err then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;
   end Wait_Activation_Group_And_Finish;

   function Task_Matches_Group
     (T : Long_Integer; Match_Gid : Boolean; Gid : Long_Integer) return Boolean
   is
   begin
      if Match_Gid then
         return Ada_Pir_Load_I64 (T + T_GROUP_ID) = Gid;
      end if;
      return Ada_Pir_Load_I32 (T + T_IS_ALLOC_TASK) = 0;
   end Task_Matches_Group;

   procedure Master_Activate_Impl
     (M : Long_Integer; Match_Gid : Boolean; Gid : Long_Integer)
   is
      Mmtx           : Long_Integer;
      Mcv            : Long_Integer;
      Unelab         : Boolean := False;
      T              : Long_Integer;
      Tmtx           : Long_Integer;
      Flag_P         : Long_Integer;
      Terminated_Any : Boolean := False;
      Qmtx           : Long_Integer;
      Grp_Buf        : Act_Group_Buf;
      Grp            : Long_Integer;
      Owner          : Long_Integer;
      Owner_Aborted  : Boolean;
   begin
      Check_Abort;
      if M = 0 then
         return;
      end if;
      Mmtx := Ada_Pir_Load_I64 (M + M_MTX);
      Mcv := Ada_Pir_Load_I64 (M + M_CV);
      Pir_Os_Mutex_Lock (Mmtx);

      T := Ada_Pir_Load_I64 (M + M_TASKS);
      while T /= 0 loop
         Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
         Pir_Os_Mutex_Lock (Tmtx);
         if Task_Matches_Group (T, Match_Gid, Gid)
           and then Ada_Pir_Load_I32 (T + T_STATE) = TS_CREATED
         then
            Flag_P := Ada_Pir_Load_I64 (T + T_BODY_ELAB_FLAG);
            if Flag_P /= 0 and then Ada_Pir_Load_U8 (Flag_P) = 0 then
               Unelab := True;
            end if;
         end if;
         Pir_Os_Mutex_Unlock (Tmtx);
         T := Ada_Pir_Load_I64 (T + T_NEXT_IN_MASTER);
      end loop;

      if Unelab then
         T := Ada_Pir_Load_I64 (M + M_TASKS);
         while T /= 0 loop
            Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
            Pir_Os_Mutex_Lock (Tmtx);
            if Task_Matches_Group (T, Match_Gid, Gid)
              and then Ada_Pir_Load_I32 (T + T_STATE) = TS_CREATED
            then
               Terminate_Unactivated_Task_Locked (M, T);
               Terminated_Any := True;
            end if;
            Pir_Os_Mutex_Unlock (Tmtx);
            T := Ada_Pir_Load_I64 (T + T_NEXT_IN_MASTER);
         end loop;
         Pir_Os_Cond_Broadcast (Mcv);
         Pir_Os_Mutex_Unlock (Mmtx);
         if Terminated_Any then
            Qmtx := Get_Quiesce_Mtx;
            Pir_Os_Mutex_Lock (Qmtx);
            Check_Quiescence_Tree_Under_Qmtx (M);
            Pir_Os_Mutex_Unlock (Qmtx);
         end if;
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
         return;
      end if;

      Grp_Buf (0) := 0;
      Grp_Buf (1) := 0;
      Grp := Long_Integer (Grp_Buf'Address);
      Owner := Ada_Pir_Load_I64 (M + M_OWNER_TASK);
      Owner_Aborted := (Owner /= 0)
        and then (Ada_Pir_Atomic_Load_I32 (Owner + T_ABORTED) /= 0);

      T := Ada_Pir_Load_I64 (M + M_TASKS);
      while T /= 0 loop
         Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
         Pir_Os_Mutex_Lock (Tmtx);
         if Task_Matches_Group (T, Match_Gid, Gid)
           and then Start_Task_Activation_Locked (M, T, Grp, Owner_Aborted)
         then
            Terminated_Any := True;
         end if;
         Pir_Os_Mutex_Unlock (Tmtx);
         T := Ada_Pir_Load_I64 (T + T_NEXT_IN_MASTER);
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

   procedure Master_Finish_And_Free (M : Long_Integer; Abort_Created : Boolean) is
      Qmtx  : Long_Integer;
      Mmtx  : Long_Integer;
      Mcv   : Long_Integer;
      T     : Long_Integer;
      Tmtx  : Long_Integer;
      List  : Long_Integer;
      Nxt   : Long_Integer;
      Dummy : Integer;
   begin
      if M = 0 then
         return;
      end if;
      Qmtx := Get_Quiesce_Mtx;
      Mmtx := Ada_Pir_Load_I64 (M + M_MTX);
      Mcv := Ada_Pir_Load_I64 (M + M_CV);

      Pir_Os_Mutex_Lock (Qmtx);
      Pir_Os_Mutex_Lock (Mmtx);
      if Abort_Created then
         T := Ada_Pir_Load_I64 (M + M_TASKS);
         while T /= 0 loop
            Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
            Pir_Os_Mutex_Lock (Tmtx);
            if Ada_Pir_Load_I32 (T + T_STATE) = TS_CREATED then
               Terminate_Unactivated_Task_Locked (M, T);
            end if;
            Pir_Os_Mutex_Unlock (Tmtx);
            T := Ada_Pir_Load_I64 (T + T_NEXT_IN_MASTER);
         end loop;
      end if;
      Ada_Pir_Store_I32 (M + M_COMPLETED, 1);
      Pir_Os_Mutex_Unlock (Mmtx);
      Check_Quiescence_Tree_Under_Qmtx (M);
      Pir_Os_Mutex_Unlock (Qmtx);

      Pir_Os_Mutex_Lock (Mmtx);
      while Ada_Pir_Load_I32 (M + M_ACTIVE_COUNT) > 0 loop
         Pir_Os_Cond_Wait (Mcv, Mmtx);
      end loop;
      List := Ada_Pir_Load_I64 (M + M_TASKS);
      Pir_Os_Mutex_Unlock (Mmtx);

      T := List;
      while T /= 0 loop
         if Ada_Pir_Load_I32 (T + T_THREAD_STARTED) /= 0 then
            Dummy := Pir_Os_Thread_Join (Ada_Pir_Load_I64 (T + T_THREAD));
            Ada_Pir_Store_I64 (T + T_THREAD, 0);
            Ada_Pir_Store_I32 (T + T_THREAD_STARTED, 0);
         end if;
         T := Ada_Pir_Load_I64 (T + T_NEXT_IN_MASTER);
      end loop;

      if M /= G_Global_Master_Ptr then
         Pir_Os_Mutex_Lock (Qmtx);
         Unlink_Child_Master (M);
         Pir_Os_Mutex_Unlock (Qmtx);
         Pir_Os_Mutex_Lock (Mmtx);
         Ada_Pir_Store_I64 (M + M_TASKS, 0);
         Pir_Os_Mutex_Unlock (Mmtx);

         -- Clear dependent tasks' T_MASTER links BEFORE freeing M so no concurrent
         -- inspector can dereference a freed master pointer.
         T := List;
         while T /= 0 loop
            Nxt := Ada_Pir_Load_I64 (T + T_NEXT_IN_MASTER);
            Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
            Pir_Os_Mutex_Lock (Tmtx);
            Ada_Pir_Store_I64 (T + T_MASTER, 0);
            Ada_Pir_Store_I64 (T + T_NEXT_IN_MASTER, 0);
            Pir_Os_Mutex_Unlock (Tmtx);
            Task_Release (T);
            T := Nxt;
         end loop;

         Pir_Os_Mutex_Free (Mmtx);
         Pir_Os_Cond_Free (Mcv);
         Pir_Os_Free (M);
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
      M         : Long_Integer := Master_Ptr;
      Sp        : Integer := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
      Gid       : Long_Integer;
      Alloc_Buf : Long_Integer;
   begin
      if M = 0 then
         M := Global_Master;
      end if;
      if Sp >= ADA_ALLOC_STACK_MAX then
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;
      Gid := ALLOC_GID_BASE
        + Ada_Pir_Atomic_Add_I64 (Long_Integer (G_Next_Alloc_Gid_Off'Address), 1);
      Alloc_Buf := Ada_Pir_Tls_Alloc_Buf;
      Ada_Pir_Store_I64 (Alloc_Buf + Long_Integer (Sp) * 16, M);
      Ada_Pir_Store_I64 (Alloc_Buf + Long_Integer (Sp) * 16 + 8, Gid);
      Ada_Pir_Tls_Set (TLS_ALLOC_SP, Long_Integer (Sp + 1));
      return Gid;
   end Master_Mark;

   procedure Pop_Alloc_Frame (Gid : Long_Integer) is
      Sp        : Integer := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
      Alloc_Buf : Long_Integer := Ada_Pir_Tls_Alloc_Buf;
      I         : Integer := Sp - 1;
      J         : Integer;
   begin
      while I >= 0 loop
         if Ada_Pir_Load_I64 (Alloc_Buf + Long_Integer (I) * 16 + 8) = Gid then
            J := I;
            while J < Sp - 1 loop
               Ada_Pir_Store_I64
                 (Alloc_Buf + Long_Integer (J) * 16,
                  Ada_Pir_Load_I64 (Alloc_Buf + Long_Integer (J + 1) * 16));
               Ada_Pir_Store_I64
                 (Alloc_Buf + Long_Integer (J) * 16 + 8,
                  Ada_Pir_Load_I64 (Alloc_Buf + Long_Integer (J + 1) * 16 + 8));
               J := J + 1;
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
      M            : Long_Integer := Master_Ptr;
      Qmtx         : Long_Integer;
      Mmtx         : Long_Integer;
      T            : Long_Integer;
      Tmtx         : Long_Integer;
      Still_Active : Boolean;
      Has_Owner    : Boolean;
   begin
      Pop_Alloc_Frame (Mark);
      if M = 0 then
         M := Global_Master;
      end if;
      Qmtx := Get_Quiesce_Mtx;
      Mmtx := Ada_Pir_Load_I64 (M + M_MTX);
      Pir_Os_Mutex_Lock (Qmtx);
      Pir_Os_Mutex_Lock (Mmtx);
      T := Ada_Pir_Load_I64 (M + M_TASKS);
      while T /= 0 loop
         Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
         Pir_Os_Mutex_Lock (Tmtx);
         if Ada_Pir_Load_I64 (T + T_GROUP_ID) = Mark
           and then Ada_Pir_Load_I32 (T + T_STATE) = TS_CREATED
         then
            Terminate_Unactivated_Task_Locked (M, T);
         end if;
         Pir_Os_Mutex_Unlock (Tmtx);
         T := Ada_Pir_Load_I64 (T + T_NEXT_IN_MASTER);
      end loop;
      Still_Active := (Ada_Pir_Load_I32 (M + M_ACTIVE_COUNT) > 0);
      Has_Owner := (Ada_Pir_Load_I64 (M + M_OWNER_TASK) /= 0);
      Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (M + M_CV));
      Pir_Os_Mutex_Unlock (Mmtx);
      if Still_Active or else Has_Owner then
         Check_Quiescence_Tree_Under_Qmtx (M);
      end if;
      Pir_Os_Mutex_Unlock (Qmtx);
   end Master_Abort_Since;

   -- =========================================================================
   -- Task Creation, Activation, Completion, Abort, Attributes
   -- =========================================================================

   function Task_Create_Impl
     (Master_Ptr       : Long_Integer;
      Body_Fn          : Long_Integer;
      Env              : Long_Integer;
      Num_Entries      : Integer;
      Force_Alloc_Task : Boolean) return Long_Integer
   is
      M         : Long_Integer := Master_Ptr;
      Nent      : Integer := Num_Entries;
      T         : Long_Integer;
      Entries   : Long_Integer;
      Open_Acc  : Long_Integer;
      Sp        : Integer;
      Alloc_Buf : Long_Integer;
      Mmtx      : Long_Integer;
   begin
      if M = 0 then
         M := Global_Master;
      end if;
      if Nent <= 0 then
         Nent := 1;
      end if;
      T := Pir_Os_Calloc (1, T_SIZE);
      Entries := Pir_Os_Calloc (Long_Integer (Nent), EQ_SIZE);
      Open_Acc := Pir_Os_Calloc (Long_Integer (Nent), 1);
      if T = 0 or else Entries = 0 or else Open_Acc = 0 then
         Pir_Os_Free (Entries);
         Pir_Os_Free (Open_Acc);
         Pir_Os_Free (T);
         Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
      end if;

      declare
         Tmtx_New : constant Long_Integer := Pir_Os_Mutex_New (0);
         Tcv_New  : constant Long_Integer := Pir_Os_Cond_New;
      begin
         if Tmtx_New = 0 or else Tcv_New = 0 then
            Pir_Os_Mutex_Free (Tmtx_New);
            Pir_Os_Cond_Free (Tcv_New);
            Pir_Os_Free (Entries);
            Pir_Os_Free (Open_Acc);
            Pir_Os_Free (T);
            Ada_Pir_Raise_Id (EXC_STORAGE_ERROR);
         end if;
         Ada_Pir_Store_I64 (T + T_MTX, Tmtx_New);
         Ada_Pir_Store_I64 (T + T_CV, Tcv_New);
      end;
      Ada_Pir_Store_I32 (T + T_REFCNT, 1);
      Ada_Pir_Store_I32 (T + T_STATE, TS_CREATED);
      Ada_Pir_Store_I32 (T + T_IS_CALLABLE, 1);
      Ada_Pir_Store_I32 (T + T_IS_TERMINATED, 0);
      Ada_Pir_Store_I64 (T + T_BODY_FN, Body_Fn);
      Ada_Pir_Store_I64 (T + T_ENV, Env);
      Ada_Pir_Store_I32 (T + T_NUM_ENTRIES, Nent);
      Ada_Pir_Store_I64 (T + T_ENTRIES, Entries);
      Ada_Pir_Store_I64 (T + T_OPEN_ACCEPT, Open_Acc);
      Ada_Pir_Store_I64 (T + T_MASTER, M);

      if Force_Alloc_Task then
         Ada_Pir_Store_I32 (T + T_IS_ALLOC_TASK, 1);
      else
         Sp := Integer (Ada_Pir_Tls_Get (TLS_ALLOC_SP));
         if Sp > 0 then
            Alloc_Buf := Ada_Pir_Tls_Alloc_Buf;
            if Ada_Pir_Load_I64 (Alloc_Buf + Long_Integer (Sp - 1) * 16) = M then
               Ada_Pir_Store_I64
                 (T + T_GROUP_ID,
                  Ada_Pir_Load_I64 (Alloc_Buf + Long_Integer (Sp - 1) * 16 + 8));
               Ada_Pir_Store_I32 (T + T_IS_ALLOC_TASK, 1);
            end if;
         end if;
      end if;

      Mmtx := Ada_Pir_Load_I64 (M + M_MTX);
      Pir_Os_Mutex_Lock (Mmtx);
      Ada_Pir_Store_I64 (T + T_NEXT_IN_MASTER, Ada_Pir_Load_I64 (M + M_TASKS));
      Ada_Pir_Store_I64 (M + M_TASKS, T);
      Ada_Pir_Store_I32 (M + M_ACTIVE_COUNT, Ada_Pir_Load_I32 (M + M_ACTIVE_COUNT) + 1);
      Pir_Os_Mutex_Unlock (Mmtx);

      return T;
   end Task_Create_Impl;

   function Task_Create
     (Master_Ptr : Long_Integer; Body_Fn : Long_Integer;
      Env : Long_Integer; Num_Entries : Integer) return Long_Integer
   is
   begin
      return Task_Create_Impl (Master_Ptr, Body_Fn, Env, Num_Entries, False);
   end Task_Create;

   function Task_Create_And_Activate
     (Master_Ptr : Long_Integer; Body_Fn : Long_Integer;
      Env : Long_Integer; Num_Entries : Integer) return Long_Integer
   is
      T              : Long_Integer;
      M              : Long_Integer;
      Grp_Buf        : Act_Group_Buf;
      Grp            : Long_Integer;
      Mmtx           : Long_Integer;
      Tmtx           : Long_Integer;
      Owner          : Long_Integer;
      Owner_Aborted  : Boolean;
      Terminated_Any : Boolean;
   begin
      Check_Abort;
      T := Task_Create_Impl (Master_Ptr, Body_Fn, Env, Num_Entries, True);
      M := Ada_Pir_Load_I64 (T + T_MASTER);
      Grp_Buf (0) := 0;
      Grp_Buf (1) := 0;
      Grp := Long_Integer (Grp_Buf'Address);
      Mmtx := Ada_Pir_Load_I64 (M + M_MTX);
      Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
      Pir_Os_Mutex_Lock (Mmtx);
      Pir_Os_Mutex_Lock (Tmtx);
      Owner := Ada_Pir_Load_I64 (M + M_OWNER_TASK);
      Owner_Aborted := (Owner /= 0)
        and then (Ada_Pir_Atomic_Load_I32 (Owner + T_ABORTED) /= 0);
      Terminated_Any := Start_Task_Activation_Locked (M, T, Grp, Owner_Aborted);
      Pir_Os_Mutex_Unlock (Tmtx);
      Wait_Activation_Group_And_Finish (M, Grp, Terminated_Any);
      return T;
   end Task_Create_And_Activate;

   procedure Task_Activated (Self_Ptr : Long_Integer) is
      T       : Long_Integer := Self_Ptr;
      Tmtx    : Long_Integer;
      Was_Act : Boolean;
      Ab      : Boolean;
      M       : Long_Integer;
      Mmtx    : Long_Integer;
   begin
      if T = 0 then
         return;
      end if;
      Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
      Pir_Os_Mutex_Lock (Tmtx);
      Was_Act := (Ada_Pir_Load_I32 (T + T_ACTIVATING) /= 0);
      Ada_Pir_Store_I32 (T + T_ACTIVATING, 0);
      if Ada_Pir_Load_I32 (T + T_STATE) = TS_ACTIVATING then
         Ada_Pir_Store_I32 (T + T_STATE, TS_RUNNING);
      end if;
      Ab := (Ada_Pir_Atomic_Load_I32 (T + T_ABORTED) /= 0);
      Pir_Os_Mutex_Unlock (Tmtx);

      M := Ada_Pir_Load_I64 (T + T_MASTER);
      if M /= 0 and then Was_Act then
         Mmtx := Ada_Pir_Load_I64 (M + M_MTX);
         Pir_Os_Mutex_Lock (Mmtx);
         Task_Account_Activation_Locked (M, T, Ab);
         Pir_Os_Mutex_Unlock (Mmtx);
      end if;
      if Ab and then T = Ada_Pir_Tls_Get (TLS_CURRENT_TASK) then
         Abort_Exit_Self (T);
      end if;
   end Task_Activated;

   procedure Task_Activation_Failed (Self_Ptr : Long_Integer) is
      T       : Long_Integer := Self_Ptr;
      Tmtx    : Long_Integer;
      Was_Act : Boolean;
      M       : Long_Integer;
      Mmtx    : Long_Integer;
   begin
      if T = 0 then
         return;
      end if;
      Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
      Pir_Os_Mutex_Lock (Tmtx);
      Was_Act := (Ada_Pir_Load_I32 (T + T_ACTIVATING) /= 0);
      Ada_Pir_Store_I32 (T + T_ACTIVATING, 0);
      Ada_Pir_Store_I32 (T + T_STATE, TS_ACTIVATION_FAILED);
      Ada_Pir_Store_I32 (T + T_IS_CALLABLE, 0);
      if Ada_Pir_Load_I64 (T + T_CHILD_MASTERS) = 0 then
         Ada_Pir_Store_I32 (T + T_IS_TERMINATED, 1);
      end if;
      Cancel_All_Queued_Calls (T);
      Pir_Os_Mutex_Unlock (Tmtx);

      M := Ada_Pir_Load_I64 (T + T_MASTER);
      if M /= 0 and then Was_Act then
         Mmtx := Ada_Pir_Load_I64 (M + M_MTX);
         Pir_Os_Mutex_Lock (Mmtx);
         Task_Account_Activation_Locked (M, T, True);
         Pir_Os_Mutex_Unlock (Mmtx);
      end if;
   end Task_Activation_Failed;

   procedure Task_Completed (Self_Ptr : Long_Integer) is
      T    : Long_Integer := Self_Ptr;
      Qmtx : Long_Integer;
      Tmtx : Long_Integer;
      St   : Integer;
      M    : Long_Integer;
   begin
      if T = 0 then
         T := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      end if;
      if T = 0 then
         return;
      end if;
      Qmtx := Get_Quiesce_Mtx;
      Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
      Pir_Os_Mutex_Lock (Qmtx);
      Pir_Os_Mutex_Lock (Tmtx);
      Ada_Pir_Store_I32 (T + T_IS_CALLABLE, 0);
      St := Ada_Pir_Load_I32 (T + T_STATE);
      if St = TS_RUNNING or else St = TS_ACTIVATING or else St = TS_ABNORMAL then
         Ada_Pir_Store_I32 (T + T_STATE, TS_COMPLETED);
      end if;
      Cancel_All_Queued_Calls (T);
      M := Ada_Pir_Load_I64 (T + T_MASTER);
      Pir_Os_Mutex_Unlock (Tmtx);
      if M /= 0 then
         Check_Quiescence_Tree_Under_Qmtx (M);
      end if;
      Pir_Os_Mutex_Unlock (Qmtx);
   end Task_Completed;

   procedure Unlink_Waiting_Callee_Call
     (Callee : Long_Integer; C_Entry : Integer; C_Call : Long_Integer)
   is
      Qmtx : Long_Integer := Get_Quiesce_Mtx;
      Cmtx : Long_Integer := Ada_Pir_Load_I64 (Callee + T_MTX);
      Wt   : Boolean := False;
      Cm   : Long_Integer := 0;
   begin
      Pir_Os_Mutex_Lock (Qmtx);
      Pir_Os_Mutex_Lock (Cmtx);
      if Ada_Pir_Load_I32 (C_Call + EC_STATE) = EC_WAITING
        and then Unlink_Call_Locked (Callee, C_Entry, C_Call)
      then
         Ada_Pir_Store_I32 (C_Call + EC_STATE, EC_CANCELLED);
         Entry_Call_Release (C_Call);
         Wt := (Ada_Pir_Load_I32 (Callee + T_WAIT_TERMINATE) /= 0);
         Cm := Ada_Pir_Load_I64 (Callee + T_MASTER);
         Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (Callee + T_CV));
      end if;
      Pir_Os_Mutex_Unlock (Cmtx);
      if Wt and then Cm /= 0 then
         Check_Quiescence_Tree_Under_Qmtx (Cm);
      end if;
      Pir_Os_Mutex_Unlock (Qmtx);
   end Unlink_Waiting_Callee_Call;

   procedure Unlink_And_Release_Waiting_Callee
     (Self      : Long_Integer;
      Callee_Io : in out Long_Integer;
      C_Entry   : Integer;
      C_Call_Io : in out Long_Integer)
   is
   begin
      if Callee_Io /= 0 and then Callee_Io /= Self and then C_Call_Io /= 0 then
         Unlink_Waiting_Callee_Call (Callee_Io, C_Entry, C_Call_Io);
      end if;
      if Callee_Io /= 0 then
         Task_Release (Callee_Io);
         Callee_Io := 0;
      end if;
      if C_Call_Io /= 0 then
         Entry_Call_Release (C_Call_Io);
         C_Call_Io := 0;
      end if;
   end Unlink_And_Release_Waiting_Callee;

   procedure Abort_Exit_If_Self_Aborted (Self_Aborted : Boolean) is
      Cur : Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
   begin
      if Cur /= 0
        and then (Self_Aborted or else Ada_Pir_Atomic_Load_I32 (Cur + T_ABORTED) /= 0)
      then
         Abort_Exit_Self (Cur);
      end if;
   end Abort_Exit_If_Self_Aborted;

   procedure Ada_Task_Abort_Impl
     (T : Long_Integer; Self_Aborted : in out Boolean)
   is
      Callee      : Long_Integer := 0;
      C_Entry     : Integer := 0;
      C_Call      : Long_Integer := 0;
      Was_Created : Boolean := False;
      Deps_Stack  : Ptr_Stack_64;
      Stack_Addr  : Long_Integer := Long_Integer (Deps_Stack'Address);
      Deps        : Long_Integer := Stack_Addr;
      N_Deps      : Integer := 0;
      Cap_Deps    : Integer := 64;
      Tmtx        : Long_Integer;
      St          : Integer;
      Cm          : Long_Integer;
      M           : Long_Integer;
      Dep_T       : Long_Integer;
   begin
      if T = 0 then
         return;
      end if;
      Tmtx := Ada_Pir_Load_I64 (T + T_MTX);

      Pir_Os_Mutex_Lock (Tmtx);
      if Ada_Pir_Load_I32 (T + T_IS_TERMINATED) = 0 then
         Ada_Pir_Atomic_Store_I32 (T + T_ABORTED, 1);
         Callee := Ada_Pir_Load_I64 (T + T_WAITING_CALLEE);
         C_Entry := Ada_Pir_Load_I32 (T + T_WAITING_ENTRY);
         C_Call := Ada_Pir_Load_I64 (T + T_WAITING_CALL);
         if Callee /= 0 then
            Task_Retain (Callee);
         end if;
         if C_Call /= 0 then
            Entry_Call_Retain (C_Call);
         end if;
      end if;
      Pir_Os_Mutex_Unlock (Tmtx);

      Unlink_And_Release_Waiting_Callee (T, Callee, C_Entry, C_Call);

      Pir_Os_Mutex_Lock (Tmtx);
      if Ada_Pir_Load_I32 (T + T_IS_TERMINATED) = 0 then
         Ada_Pir_Atomic_Store_I32 (T + T_ABORTED, 1);
         Ada_Pir_Store_I32 (T + T_IS_CALLABLE, 0);
         St := Ada_Pir_Load_I32 (T + T_STATE);
         if St = TS_CREATED then
            Was_Created := True;
            Ada_Pir_Store_I32 (T + T_STATE, TS_TERMINATED);
            Ada_Pir_Store_I32 (T + T_IS_TERMINATED, 1);
         elsif St /= TS_COMPLETED and then St /= TS_ACTIVATION_FAILED then
            Ada_Pir_Store_I32 (T + T_STATE, TS_ABNORMAL);
         end if;
         Callee := Ada_Pir_Load_I64 (T + T_WAITING_CALLEE);
         C_Entry := Ada_Pir_Load_I32 (T + T_WAITING_ENTRY);
         C_Call := Ada_Pir_Load_I64 (T + T_WAITING_CALL);
         if Callee /= 0 then
            Task_Retain (Callee);
         end if;
         if C_Call /= 0 then
            Entry_Call_Retain (C_Call);
         end if;
         Cancel_Queued_Calls_Only (T);
         Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (T + T_CV));
      end if;
      Cm := Ada_Pir_Load_I64 (T + T_CHILD_MASTERS);
      while Cm /= 0 loop
         Snapshot_Master_Tasks (Cm, T, Deps, N_Deps, Cap_Deps, Stack_Addr);
         Cm := Ada_Pir_Load_I64 (Cm + M_NEXT_CHILD);
      end loop;
      Pir_Os_Mutex_Unlock (Tmtx);

      Unlink_And_Release_Waiting_Callee (T, Callee, C_Entry, C_Call);

      M := Ada_Pir_Load_I64 (T + T_MASTER);
      if Was_Created and then M /= 0 then
         Master_Decrement_Active_And_Quiesce (M, T, True, False);
      end if;

      for I in Integer range 0 .. N_Deps - 1 loop
         Dep_T := Ada_Pir_Load_I64 (Deps + Long_Integer (I) * 8);
         Ada_Task_Abort_Impl (Dep_T, Self_Aborted);
         Task_Release (Dep_T);
      end loop;
      if Deps /= Stack_Addr then
         Pir_Os_Free (Deps);
      end if;

      if T = Ada_Pir_Tls_Get (TLS_CURRENT_TASK) then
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
      Ada_Task_Abort_Impl (Task_Ptr, Self_Aborted);
      Abort_Exit_If_Self_Aborted (Self_Aborted);
   end Task_Abort;

   procedure Task_Abort_List (Tasks : Long_Integer; Count : Integer) is
      Self_Aborted : Boolean := False;
      T            : Long_Integer;
   begin
      Check_Abort;
      if Tasks = 0 or else Count <= 0 then
         return;
      end if;
      for I in Integer range 0 .. Count - 1 loop
         T := Ada_Pir_Load_I64 (Tasks + Long_Integer (I) * 8);
         if T /= 0 then
            Ada_Task_Abort_Impl (T, Self_Aborted);
         end if;
      end loop;
      Abort_Exit_If_Self_Aborted (Self_Aborted);
   end Task_Abort_List;

   function Task_Callable (Task_Ptr : Long_Integer) return Boolean is
      Tmtx : Long_Integer;
      R    : Boolean;
   begin
      if Task_Ptr = 0 then
         return False;
      end if;
      Tmtx := Ada_Pir_Load_I64 (Task_Ptr + T_MTX);
      Pir_Os_Mutex_Lock (Tmtx);
      R := Ada_Pir_Load_I32 (Task_Ptr + T_IS_CALLABLE) /= 0;
      Pir_Os_Mutex_Unlock (Tmtx);
      return R;
   end Task_Callable;

   function Task_Terminated (Task_Ptr : Long_Integer) return Boolean is
      Tmtx : Long_Integer;
      R    : Boolean;
   begin
      if Task_Ptr = 0 then
         return True;
      end if;
      Tmtx := Ada_Pir_Load_I64 (Task_Ptr + T_MTX);
      Pir_Os_Mutex_Lock (Tmtx);
      R := Ada_Pir_Load_I32 (Task_Ptr + T_IS_TERMINATED) /= 0;
      Pir_Os_Mutex_Unlock (Tmtx);
      return R;
   end Task_Terminated;

   function Entry_Count (Task_Ptr : Long_Integer; Entry_Idx : Integer) return Integer is
      Tmtx : Long_Integer;
      C    : Integer;
   begin
      if Task_Ptr = 0 or else Entry_Idx < 0
        or else Entry_Idx >= Ada_Pir_Load_I32 (Task_Ptr + T_NUM_ENTRIES)
      then
         return 0;
      end if;
      Tmtx := Ada_Pir_Load_I64 (Task_Ptr + T_MTX);
      Pir_Os_Mutex_Lock (Tmtx);
      C := Ada_Pir_Load_I32 (Entry_Q_Addr (Task_Ptr, Entry_Idx) + EQ_COUNT);
      Pir_Os_Mutex_Unlock (Tmtx);
      return C;
   end Entry_Count;

   -- =========================================================================
   -- Delay Statement (LRM 9.6)
   -- =========================================================================

   function Delay_Remaining_Ns
     (End_Mono : Long_Integer; Start_Real : Long_Integer; Dur_Ns : Long_Integer)
      return Long_Integer
   is
      Rem_Ns   : Long_Integer := End_Mono - Pir_Os_Clock_Mono_Ns;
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
      Dur        : Long_Integer := Clamp_Delay_Ns (Duration_Ns);
      Self       : Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      Tmtx       : Long_Integer;
      Tcv        : Long_Integer;
      End_Mono   : Long_Integer;
      Start_Real : Long_Integer;
      Rem_Ns     : Long_Integer;
      Rc         : Integer;
   begin
      if Self /= 0 then
         Tmtx := Ada_Pir_Load_I64 (Self + T_MTX);
         Tcv := Ada_Pir_Load_I64 (Self + T_CV);
         Pir_Os_Mutex_Lock (Tmtx);
         if Ada_Pir_Atomic_Load_I32 (Self + T_ABORTED) /= 0 then
            Pir_Os_Mutex_Unlock (Tmtx);
            Abort_Exit_Self (Self);
         end if;
         if Dur > 0 then
            End_Mono := Pir_Os_Clock_Mono_Ns + Dur;
            Start_Real := Pir_Os_Clock_Wall_Ns;
            while Ada_Pir_Atomic_Load_I32 (Self + T_ABORTED) = 0 loop
               Rem_Ns := Delay_Remaining_Ns (End_Mono, Start_Real, Dur);
               if Rem_Ns <= 0 then
                  exit;
               end if;
               Rc := Pir_Os_Cond_Timedwait_Ns (Tcv, Tmtx, Rem_Ns);
               if Rc /= PIR_OK and then Rc /= PIR_ERR_TIMEDOUT and then Rc /= PIR_ERR_INTR then
                  exit;
               end if;
            end loop;
            if Ada_Pir_Atomic_Load_I32 (Self + T_ABORTED) /= 0 then
               Pir_Os_Mutex_Unlock (Tmtx);
               Abort_Exit_Self (Self);
            end if;
         end if;
         Pir_Os_Mutex_Unlock (Tmtx);
         return;
      end if;

      if Dur <= 0 then
         return;
      end if;
      End_Mono := Pir_Os_Clock_Mono_Ns + Dur;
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
     (T : Long_Integer; Entry_Idx : Integer; C : Long_Integer)
   is
      Q    : Long_Integer := Entry_Q_Addr (T, Entry_Idx);
      Tail : Long_Integer;
   begin
      Entry_Call_Retain (C);
      Ada_Pir_Store_I64 (C + EC_NEXT, 0);
      Tail := Ada_Pir_Load_I64 (Q + EQ_TAIL);
      if Tail /= 0 then
         Ada_Pir_Store_I64 (Tail + EC_NEXT, C);
      else
         Ada_Pir_Store_I64 (Q + EQ_HEAD, C);
      end if;
      Ada_Pir_Store_I64 (Q + EQ_TAIL, C);
      Ada_Pir_Store_I32 (Q + EQ_COUNT, Ada_Pir_Load_I32 (Q + EQ_COUNT) + 1);
   end Enqueue_Call_Locked;

   function Unlink_Call_Locked
     (T : Long_Integer; Entry_Idx : Integer; Target : Long_Integer) return Boolean
   is
      Q    : Long_Integer := Entry_Q_Addr (T, Entry_Idx);
      Prev : Long_Integer := 0;
      Cur  : Long_Integer := Ada_Pir_Load_I64 (Q + EQ_HEAD);
      Nxt  : Long_Integer;
   begin
      while Cur /= 0 loop
         if Cur = Target then
            Nxt := Ada_Pir_Load_I64 (Cur + EC_NEXT);
            if Prev /= 0 then
               Ada_Pir_Store_I64 (Prev + EC_NEXT, Nxt);
            else
               Ada_Pir_Store_I64 (Q + EQ_HEAD, Nxt);
            end if;
            if Ada_Pir_Load_I64 (Q + EQ_TAIL) = Cur then
               Ada_Pir_Store_I64 (Q + EQ_TAIL, Prev);
            end if;
            Ada_Pir_Store_I64 (Cur + EC_NEXT, 0);
            Ada_Pir_Store_I32 (Q + EQ_COUNT, Ada_Pir_Load_I32 (Q + EQ_COUNT) - 1);
            return True;
         end if;
         Prev := Cur;
         Cur := Ada_Pir_Load_I64 (Cur + EC_NEXT);
      end loop;
      return False;
   end Unlink_Call_Locked;

   function Dequeue_Call_Locked
     (T : Long_Integer; Entry_Idx : Integer) return Long_Integer
   is
      Q    : Long_Integer := Entry_Q_Addr (T, Entry_Idx);
      C    : Long_Integer := Ada_Pir_Load_I64 (Q + EQ_HEAD);
      Nxt  : Long_Integer;
   begin
      if C = 0 then
         return 0;
      end if;
      Nxt := Ada_Pir_Load_I64 (C + EC_NEXT);
      Ada_Pir_Store_I64 (Q + EQ_HEAD, Nxt);
      if Nxt = 0 then
         Ada_Pir_Store_I64 (Q + EQ_TAIL, 0);
      end if;
      Ada_Pir_Store_I64 (C + EC_NEXT, 0);
      Ada_Pir_Store_I32 (Q + EQ_COUNT, Ada_Pir_Load_I32 (Q + EQ_COUNT) - 1);
      return C;
   end Dequeue_Call_Locked;

   procedure Entry_Call_Register_Waiter
     (Self : Long_Integer; T : Long_Integer; Entry_Idx : Integer; Call_P : Long_Integer)
   is
      Smtx : Long_Integer;
   begin
      if Self = 0 then
         return;
      end if;
      Smtx := Ada_Pir_Load_I64 (Self + T_MTX);
      Pir_Os_Mutex_Lock (Smtx);
      if Ada_Pir_Atomic_Load_I32 (Self + T_ABORTED) /= 0 then
         Pir_Os_Mutex_Unlock (Smtx);
         Entry_Call_Release (Call_P);
         Abort_Exit_Self (Self);
      end if;
      Ada_Pir_Store_I64 (Self + T_WAITING_CALLEE, T);
      Ada_Pir_Store_I32 (Self + T_WAITING_ENTRY, Entry_Idx);
      Ada_Pir_Store_I64 (Self + T_WAITING_CALL, Call_P);
      Pir_Os_Mutex_Unlock (Smtx);
   end Entry_Call_Register_Waiter;

   procedure Entry_Call_Finish_Waiter
     (Self : Long_Integer; Call_P : Long_Integer; Do_Check_Abort : Boolean)
   is
      Smtx : Long_Integer;
      Ab   : Boolean := False;
   begin
      if Self /= 0 then
         Smtx := Ada_Pir_Load_I64 (Self + T_MTX);
         Pir_Os_Mutex_Lock (Smtx);
         Ada_Pir_Store_I64 (Self + T_WAITING_CALLEE, 0);
         Ada_Pir_Store_I64 (Self + T_WAITING_CALL, 0);
         if Do_Check_Abort then
            Ab := (Ada_Pir_Atomic_Load_I32 (Self + T_ABORTED) /= 0);
         end if;
         Pir_Os_Mutex_Unlock (Smtx);
         Entry_Call_Release (Call_P);
         if Ab then
            Abort_Exit_Self (Self);
         end if;
      else
         Entry_Call_Release (Call_P);
      end if;
   end Entry_Call_Finish_Waiter;

   procedure Entry_Call_Lock_Target_Or_Bail
     (Self : Long_Integer; T : Long_Integer; Call_P : Long_Integer)
   is
      Tmtx : Long_Integer := Ada_Pir_Load_I64 (T + T_MTX);
   begin
      Pir_Os_Mutex_Lock (Tmtx);
      if Self /= 0 and then Ada_Pir_Atomic_Load_I32 (Self + T_ABORTED) /= 0 then
         Pir_Os_Mutex_Unlock (Tmtx);
         Entry_Call_Finish_Waiter (Self, Call_P, False);
         Abort_Exit_Self (Self);
      end if;
      if Ada_Pir_Load_I32 (T + T_IS_CALLABLE) = 0 then
         Pir_Os_Mutex_Unlock (Tmtx);
         Entry_Call_Finish_Waiter (Self, Call_P, False);
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;
   end Entry_Call_Lock_Target_Or_Bail;

   function Cancel_Timed_Call_Locked
     (T : Long_Integer; Entry_Idx : Integer; Call_P : Long_Integer) return Boolean
   is
      Tmtx : Long_Integer := Ada_Pir_Load_I64 (T + T_MTX);
      Tcv  : Long_Integer := Ada_Pir_Load_I64 (T + T_CV);
      Qmtx : Long_Integer;
      Wt   : Boolean;
      Cm   : Long_Integer;
   begin
      if Ada_Pir_Load_I32 (T + T_WAIT_TERMINATE) = 0 then
         if Ada_Pir_Load_I32 (Call_P + EC_STATE) = EC_WAITING
           and then Unlink_Call_Locked (T, Entry_Idx, Call_P)
         then
            Ada_Pir_Store_I32 (Call_P + EC_STATE, EC_CANCELLED);
            Entry_Call_Release (Call_P);
            Pir_Os_Cond_Broadcast (Tcv);
            Pir_Os_Mutex_Unlock (Tmtx);
            return True;
         end if;
         return False;
      end if;

      Pir_Os_Mutex_Unlock (Tmtx);
      Qmtx := Get_Quiesce_Mtx;
      Pir_Os_Mutex_Lock (Qmtx);
      Pir_Os_Mutex_Lock (Tmtx);
      if Ada_Pir_Load_I32 (Call_P + EC_STATE) = EC_WAITING
        and then Unlink_Call_Locked (T, Entry_Idx, Call_P)
      then
         Wt := (Ada_Pir_Load_I32 (T + T_WAIT_TERMINATE) /= 0);
         Cm := Ada_Pir_Load_I64 (T + T_MASTER);
         Ada_Pir_Store_I32 (Call_P + EC_STATE, EC_CANCELLED);
         Entry_Call_Release (Call_P);
         Pir_Os_Cond_Broadcast (Tcv);
         Pir_Os_Mutex_Unlock (Tmtx);
         if Wt and then Cm /= 0 then
            Check_Quiescence_Tree_Under_Qmtx (Cm);
         end if;
         Pir_Os_Mutex_Unlock (Qmtx);
         return True;
      end if;
      Pir_Os_Mutex_Unlock (Qmtx);
      return False;
   end Cancel_Timed_Call_Locked;

   function Entry_Call_Common
     (Target_Ptr : Long_Integer; Entry_Idx : Integer;
      Params : Long_Integer; Mode_In : Integer; Delay_Val : Long_Integer)
      return Integer
   is
      Mode        : Integer := Mode_In;
      Self        : Long_Integer;
      T           : Long_Integer := Target_Ptr;
      Is_Cond     : Integer;
      Call_P      : Long_Integer;
      End_Mono    : Long_Integer := 0;
      Tmtx        : Long_Integer;
      Tcv         : Long_Integer;
      Oa          : Long_Integer;
      Rem_Ns      : Long_Integer;
      Cancel_Now  : Boolean;
      Rc          : Integer;
      Final_State : Integer;
      Exc         : Long_Integer;
   begin
      if Mode = EC_MODE_TIMED and then Delay_Val <= 0 then
         Mode := EC_MODE_COND;
      end if;
      Self := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      if Self /= 0 and then Ada_Pir_Atomic_Load_I32 (Self + T_ABORTED) /= 0 then
         Abort_Exit_Self (Self);
      end if;

      if T = 0 or else Entry_Idx < 0
        or else Entry_Idx >= Ada_Pir_Load_I32 (T + T_NUM_ENTRIES)
      then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;

      if Mode = EC_MODE_COND then
         Is_Cond := 1;
      else
         Is_Cond := 0;
      end if;
      Call_P := Entry_Call_Alloc (Entry_Idx, Params, Is_Cond);
      if Mode = EC_MODE_TIMED then
         End_Mono := Pir_Os_Clock_Mono_Ns + Clamp_Delay_Ns (Delay_Val);
      end if;

      Entry_Call_Register_Waiter (Self, T, Entry_Idx, Call_P);
      Entry_Call_Lock_Target_Or_Bail (Self, T, Call_P);
      Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
      Tcv := Ada_Pir_Load_I64 (T + T_CV);

      if Is_Cond /= 0 then
         Oa := Ada_Pir_Load_I64 (T + T_OPEN_ACCEPT);
         if Ada_Pir_Load_U8 (Oa + Long_Integer (Entry_Idx)) = 0
           or else Ada_Pir_Load_I32 (Entry_Q_Addr (T, Entry_Idx) + EQ_COUNT) > 0
         then
            Pir_Os_Mutex_Unlock (Tmtx);
            Entry_Call_Finish_Waiter (Self, Call_P, True);
            return 0;
         end if;
      end if;

      Enqueue_Call_Locked (T, Entry_Idx, Call_P);
      Pir_Os_Cond_Broadcast (Tcv);

      if Mode = EC_MODE_TIMED then
         while Ada_Pir_Load_I32 (Call_P + EC_STATE) = EC_WAITING loop
            Rem_Ns := End_Mono - Pir_Os_Clock_Mono_Ns;
            Cancel_Now := (Rem_Ns <= 0);
            if not Cancel_Now then
               Rc := Pir_Os_Cond_Timedwait_Ns (Tcv, Tmtx, Rem_Ns);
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
         while Ada_Pir_Load_I32 (Call_P + EC_STATE) = EC_ACCEPTED loop
            Pir_Os_Cond_Wait (Tcv, Tmtx);
         end loop;
      else
         while Ada_Pir_Load_I32 (Call_P + EC_STATE) = EC_WAITING
           or else Ada_Pir_Load_I32 (Call_P + EC_STATE) = EC_ACCEPTED
         loop
            Pir_Os_Cond_Wait (Tcv, Tmtx);
         end loop;
      end if;

      Final_State := Ada_Pir_Load_I32 (Call_P + EC_STATE);
      Exc := Ada_Pir_Load_I64 (Call_P + EC_RAISED_EXC);
      Pir_Os_Mutex_Unlock (Tmtx);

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

   procedure Rendezvous_Inherit_Priority_Locked (T : Long_Integer; C : Long_Integer) is
      Caller_Prio : Integer := Ada_Pir_Load_I32 (C + EC_CALLER_PRIO);
      Has_P       : Integer := Ada_Pir_Load_I32 (T + T_HAS_PRIORITY);
      Acc_P       : Integer := Ada_Pir_Load_I32 (T + T_PRIORITY);
      Tok         : Long_Integer;
   begin
      Ada_Pir_Store_I32 (C + EC_SAVED_HAS_PRIO, Has_P);
      Ada_Pir_Store_I32 (C + EC_SAVED_PRIO, Acc_P);
      Ada_Pir_Store_I32 (C + EC_PRIO_BOOSTED, 0);
      Ada_Pir_Store_I64 (C + EC_PRIO_TOKEN, 0);
      if Caller_Prio >= 0 and then (Has_P = 0 or else Caller_Prio > Acc_P) then
         Tok := Pir_Os_Thread_Prio_Push (Caller_Prio);
         if Tok /= 0 then
            Ada_Pir_Store_I32 (C + EC_PRIO_BOOSTED, 1);
            Ada_Pir_Store_I64 (C + EC_PRIO_TOKEN, Tok);
         end if;
         Ada_Pir_Store_I32 (T + T_HAS_PRIORITY, 1);
         Ada_Pir_Store_I32 (T + T_PRIORITY, Caller_Prio);
      end if;
   end Rendezvous_Inherit_Priority_Locked;

   function Accept_Activate_Call_Locked
     (T : Long_Integer; Entry_Idx : Integer;
      Params_Out : Long_Integer; Call_Out : Long_Integer) return Long_Integer
   is
      C : Long_Integer := Dequeue_Call_Locked (T, Entry_Idx);
   begin
      if C /= 0 then
         Ada_Pir_Store_I32 (C + EC_STATE, EC_ACCEPTED);
         Ada_Pir_Store_I64 (C + EC_PREV_ACTIVE, Ada_Pir_Load_I64 (T + T_ACTIVE_CALLS));
         Ada_Pir_Store_I64 (T + T_ACTIVE_CALLS, C);
         Rendezvous_Inherit_Priority_Locked (T, C);
         if Params_Out /= 0 then
            Ada_Pir_Store_I64 (Params_Out, Ada_Pir_Load_I64 (C + EC_PARAMS));
         end if;
         if Call_Out /= 0 then
            Ada_Pir_Store_I64 (Call_Out, C);
         end if;
      end if;
      return C;
   end Accept_Activate_Call_Locked;

   function Accept_Begin
     (Self_Ptr : Long_Integer; Entry_Idx : Integer; Params_Out : Long_Integer)
      return Long_Integer
   is
      T    : Long_Integer := Self_Ptr;
      Tmtx : Long_Integer;
      Tcv  : Long_Integer;
      Oa   : Long_Integer;
      Q    : Long_Integer;
      C    : Long_Integer;
   begin
      if T = 0 then
         T := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      end if;
      if T = 0 or else Entry_Idx < 0
        or else Entry_Idx >= Ada_Pir_Load_I32 (T + T_NUM_ENTRIES)
      then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;

      Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
      Tcv := Ada_Pir_Load_I64 (T + T_CV);
      Oa := Ada_Pir_Load_I64 (T + T_OPEN_ACCEPT);
      Q := Entry_Q_Addr (T, Entry_Idx);

      Pir_Os_Mutex_Lock (Tmtx);
      Ada_Pir_Store_U8 (Oa + Long_Integer (Entry_Idx), 1);
      while Ada_Pir_Load_I32 (Q + EQ_COUNT) = 0
        and then Ada_Pir_Atomic_Load_I32 (T + T_ABORTED) = 0
      loop
         Pir_Os_Cond_Wait (Tcv, Tmtx);
      end loop;
      Ada_Pir_Store_U8 (Oa + Long_Integer (Entry_Idx), 0);
      if Ada_Pir_Atomic_Load_I32 (T + T_ABORTED) /= 0 then
         Pir_Os_Mutex_Unlock (Tmtx);
         Abort_Exit_Self (T);
      end if;
      C := Accept_Activate_Call_Locked (T, Entry_Idx, Params_Out, 0);
      Pir_Os_Mutex_Unlock (Tmtx);
      return C;
   end Accept_Begin;

   procedure Accept_End
     (Self_Ptr : Long_Integer; Call_Ptr : Long_Integer; Raised_Exc : Long_Integer)
   is
      T     : Long_Integer := Self_Ptr;
      C     : Long_Integer := Call_Ptr;
      Tmtx  : Long_Integer;
      Prev  : Long_Integer := 0;
      Cur   : Long_Integer;
      Found : Boolean := False;
      Ab    : Boolean;
   begin
      if T = 0 then
         T := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      end if;
      if T = 0 or else C = 0 then
         return;
      end if;
      Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
      Pir_Os_Mutex_Lock (Tmtx);

      Cur := Ada_Pir_Load_I64 (T + T_ACTIVE_CALLS);
      while Cur /= 0 loop
         if Cur = C then
            if Prev = 0 then
               Ada_Pir_Store_I64 (T + T_ACTIVE_CALLS, Ada_Pir_Load_I64 (C + EC_PREV_ACTIVE));
            else
               Ada_Pir_Store_I64 (Prev + EC_PREV_ACTIVE, Ada_Pir_Load_I64 (C + EC_PREV_ACTIVE));
            end if;
            Found := True;
            exit;
         end if;
         Prev := Cur;
         Cur := Ada_Pir_Load_I64 (Cur + EC_PREV_ACTIVE);
      end loop;

      Ab := (Ada_Pir_Atomic_Load_I32 (T + T_ABORTED) /= 0);
      if Found then
         Ada_Pir_Store_I32 (T + T_HAS_PRIORITY, Ada_Pir_Load_I32 (C + EC_SAVED_HAS_PRIO));
         Ada_Pir_Store_I32 (T + T_PRIORITY, Ada_Pir_Load_I32 (C + EC_SAVED_PRIO));
         if Ada_Pir_Load_I32 (C + EC_PRIO_BOOSTED) /= 0 then
            Pir_Os_Thread_Prio_Pop (Ada_Pir_Load_I64 (C + EC_PRIO_TOKEN));
         end if;
         Ada_Pir_Store_I64 (C + EC_PREV_ACTIVE, 0);
         if Ab and then Raised_Exc = 0 then
            Ada_Pir_Store_I64 (C + EC_RAISED_EXC, 0);
            Ada_Pir_Store_I32 (C + EC_STATE, EC_TASKING_ERROR);
         else
            Ada_Pir_Store_I64 (C + EC_RAISED_EXC, Raised_Exc);
            Ada_Pir_Store_I32 (C + EC_STATE, EC_DONE);
         end if;
         Entry_Call_Release (C);
      end if;
      Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (T + T_CV));
      Pir_Os_Mutex_Unlock (Tmtx);

      if Ab and then T = Ada_Pir_Tls_Get (TLS_CURRENT_TASK) then
         Abort_Exit_Self (T);
      end if;
   end Accept_End;

   function Select_Wait
     (Self_Ptr : Long_Integer; N_Alts : Integer;
      Alt_Kinds : Long_Integer; Entry_Indices : Long_Integer;
      Delays_Ns : Long_Integer; Has_Else : Integer;
      Params_Out : Long_Integer; Call_Out : Long_Integer) return Integer
   is
      T                  : Long_Integer := Self_Ptr;
      Has_Open           : Boolean := False;
      Has_Open_Delay     : Boolean := False;
      Best_Delay_Alt     : Integer := -1;
      Best_Delay_Ns      : Long_Integer := 0;
      Has_Open_Terminate : Boolean := False;
      Kind               : Integer;
      Dval               : Long_Integer;
      Tmtx               : Long_Integer;
      Tcv                : Long_Integer;
      Nent               : Integer;
      Oa                 : Long_Integer;
      Eidx               : Integer;
      Dummy_C            : Long_Integer;
      End_Mono           : Long_Integer := 0;
      M                  : Long_Integer;
      Qmtx               : Long_Integer;
      Chosen             : Integer := -2;
      Was_Aborted        : Boolean := False;
      Found              : Integer;
      Rem_Ns             : Long_Integer;
      Rc                 : Integer;
      Cancelled_Any_Cond : Boolean := False;
      Cur                : Long_Integer;
      Nxt                : Long_Integer;
   begin
      if T = 0 then
         T := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      end if;
      if T = 0 or else N_Alts < 0 or else (N_Alts > 0 and then Alt_Kinds = 0) then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;

      if Ada_Pir_Atomic_Load_I32 (T + T_ABORTED) /= 0 then
         Abort_Exit_Self (T);
      end if;

      for I in Integer range 0 .. N_Alts - 1 loop
         Kind := Ada_Pir_Load_I32 (Alt_Kinds + Long_Integer (I) * 4);
         if Kind = ALT_ACCEPT then
            Has_Open := True;
         elsif Kind = ALT_DELAY then
            if Delays_Ns = 0 then
               Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
            end if;
            Has_Open := True;
            Dval := Ada_Pir_Load_I64 (Delays_Ns + Long_Integer (I) * 8);
            if not Has_Open_Delay or else Dval < Best_Delay_Ns then
               Has_Open_Delay := True;
               Best_Delay_Ns := Dval;
               Best_Delay_Alt := I;
            end if;
         elsif Kind = ALT_TERMINATE then
            Has_Open := True;
            Has_Open_Terminate := True;
         end if;
      end loop;

      if not Has_Open and then Has_Else = 0 then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;

      Tmtx := Ada_Pir_Load_I64 (T + T_MTX);
      Tcv := Ada_Pir_Load_I64 (T + T_CV);
      Nent := Ada_Pir_Load_I32 (T + T_NUM_ENTRIES);
      Oa := Ada_Pir_Load_I64 (T + T_OPEN_ACCEPT);

      Pir_Os_Mutex_Lock (Tmtx);
      if Ada_Pir_Atomic_Load_I32 (T + T_ABORTED) /= 0 then
         Pir_Os_Mutex_Unlock (Tmtx);
         Abort_Exit_Self (T);
      end if;

      -- 1. Check for any immediately ready open accept
      for I in Integer range 0 .. N_Alts - 1 loop
         if Ada_Pir_Load_I32 (Alt_Kinds + Long_Integer (I) * 4) = ALT_ACCEPT
           and then Entry_Indices /= 0
         then
            Eidx := Ada_Pir_Load_I32 (Entry_Indices + Long_Integer (I) * 4);
            if Eidx >= 0 and then Eidx < Nent
              and then Ada_Pir_Load_I32 (Entry_Q_Addr (T, Eidx) + EQ_COUNT) > 0
            then
               Dummy_C := Accept_Activate_Call_Locked (T, Eidx, Params_Out, Call_Out);
               Pir_Os_Mutex_Unlock (Tmtx);
               return I;
            end if;
         end if;
      end loop;

      -- 2. Else branch
      if Has_Else /= 0 then
         Pir_Os_Mutex_Unlock (Tmtx);
         return -1;
      end if;

      -- 3. Immediate zero/negative delay
      if Has_Open_Delay and then Best_Delay_Ns <= 0 then
         Pir_Os_Mutex_Unlock (Tmtx);
         return Best_Delay_Alt;
      end if;

      -- 4. Mark all open accept entries
      for I in Integer range 0 .. N_Alts - 1 loop
         if Ada_Pir_Load_I32 (Alt_Kinds + Long_Integer (I) * 4) = ALT_ACCEPT
           and then Entry_Indices /= 0
         then
            Eidx := Ada_Pir_Load_I32 (Entry_Indices + Long_Integer (I) * 4);
            if Eidx >= 0 and then Eidx < Nent then
               Ada_Pir_Store_U8 (Oa + Long_Integer (Eidx), 1);
            end if;
         end if;
      end loop;

      if Has_Open_Delay then
         End_Mono := Pir_Os_Clock_Mono_Ns + Clamp_Delay_Ns (Best_Delay_Ns);
      end if;

      M := Ada_Pir_Load_I64 (T + T_MASTER);
      if Has_Open_Terminate and then M /= 0 then
         Ada_Pir_Store_I32 (T + T_WAIT_TERMINATE, 1);
         Pir_Os_Mutex_Unlock (Tmtx);
         Qmtx := Get_Quiesce_Mtx;
         Pir_Os_Mutex_Lock (Qmtx);
         Check_Quiescence_Tree_Under_Qmtx (M);
         Pir_Os_Mutex_Unlock (Qmtx);
         Pir_Os_Mutex_Lock (Tmtx);
      end if;

      loop
         if Ada_Pir_Atomic_Load_I32 (T + T_ABORTED) /= 0 then
            Was_Aborted := True;
            Chosen := -2;
            exit;
         end if;
         if Has_Open_Terminate and then Ada_Pir_Load_I32 (T + T_TERM_COMMITTED) /= 0 then
            Chosen := -2;
            exit;
         end if;
         Found := -1;
         for I in Integer range 0 .. N_Alts - 1 loop
            if Ada_Pir_Load_I32 (Alt_Kinds + Long_Integer (I) * 4) = ALT_ACCEPT
              and then Entry_Indices /= 0
            then
               Eidx := Ada_Pir_Load_I32 (Entry_Indices + Long_Integer (I) * 4);
               if Eidx >= 0 and then Eidx < Nent
                 and then Ada_Pir_Load_I32 (Entry_Q_Addr (T, Eidx) + EQ_COUNT) > 0
               then
                  Found := I;
                  exit;
               end if;
            end if;
         end loop;
         if Found >= 0 then
            Eidx := Ada_Pir_Load_I32 (Entry_Indices + Long_Integer (Found) * 4);
            Dummy_C := Accept_Activate_Call_Locked (T, Eidx, Params_Out, Call_Out);
            Chosen := Found;
            exit;
         end if;
         if Has_Open_Delay then
            Rem_Ns := End_Mono - Pir_Os_Clock_Mono_Ns;
            if Rem_Ns <= 0 then
               Chosen := Best_Delay_Alt;
               exit;
            end if;
            Rc := Pir_Os_Cond_Timedwait_Ns (Tcv, Tmtx, Rem_Ns);
            if Rc /= PIR_OK and then Rc /= PIR_ERR_TIMEDOUT and then Rc /= PIR_ERR_INTR then
               Chosen := Best_Delay_Alt;
               exit;
            end if;
         else
            Pir_Os_Cond_Wait (Tcv, Tmtx);
         end if;
      end loop;

      for I in Integer range 0 .. N_Alts - 1 loop
         if Ada_Pir_Load_I32 (Alt_Kinds + Long_Integer (I) * 4) = ALT_ACCEPT
           and then Entry_Indices /= 0
         then
            Eidx := Ada_Pir_Load_I32 (Entry_Indices + Long_Integer (I) * 4);
            if Eidx >= 0 and then Eidx < Nent then
               Ada_Pir_Store_U8 (Oa + Long_Integer (Eidx), 0);
               Cur := Ada_Pir_Load_I64 (Entry_Q_Addr (T, Eidx) + EQ_HEAD);
               while Cur /= 0 loop
                  Nxt := Ada_Pir_Load_I64 (Cur + EC_NEXT);
                  if Ada_Pir_Load_I32 (Cur + EC_IS_COND) /= 0
                    and then Ada_Pir_Load_I32 (Cur + EC_STATE) = EC_WAITING
                  then
                     if Unlink_Call_Locked (T, Eidx, Cur) then
                        Ada_Pir_Store_I32 (Cur + EC_STATE, EC_CANCELLED);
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
         Pir_Os_Cond_Broadcast (Tcv);
      end if;

      if Has_Open_Terminate and then Ada_Pir_Load_I32 (T + T_WAIT_TERMINATE) /= 0 then
         Ada_Pir_Store_I32 (T + T_WAIT_TERMINATE, 0);
      end if;
      Pir_Os_Mutex_Unlock (Tmtx);

      if Was_Aborted then
         Abort_Exit_Self (T);
      end if;
      return Chosen;
   end Select_Wait;

end Ada_Rt_Task;
