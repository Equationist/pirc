-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Ada 95 Chapter 9 Concurrency Runtime C-ABI contract:
-- Tasks, masters, rendezvous, delay / delay until, abort,
-- Protected Objects (mutex, barriers, entry queues, requeue),
-- and Asynchronous Transfer of Control (select ... then abort).

package Ada95_Rt_Conc is

   -- Masters & Tasks
   function Master_Enter return Long_Integer;
   pragma Export (C, Master_Enter, "__ada_master_enter");

   function Master_Env return Long_Integer;
   pragma Export (C, Master_Env, "__ada_master_env");

   procedure Master_Activate (Master : Long_Integer);
   pragma Export (C, Master_Activate, "__ada_master_activate");

   procedure Master_Leave (Master : Long_Integer);
   pragma Export (C, Master_Leave, "__ada_master_leave");

   function Task_Create (Master, Body_Fn, Env : Long_Integer; Num_Entries : Integer) return Long_Integer;
   pragma Export (C, Task_Create, "__ada_task_create");

   function Task_Create_Ex (Master, Body_Fn, Env, Disc : Long_Integer; Num_Entries : Integer) return Long_Integer;
   pragma Export (C, Task_Create_Ex, "__ada_task_create_ex");

   function Task_Disc (Task_Ptr : Long_Integer) return Long_Integer;
   pragma Export (C, Task_Disc, "__ada_task_disc");

   procedure Task_Activated (Self : Long_Integer);
   pragma Export (C, Task_Activated, "__ada_task_activated");

   procedure Task_Completed (Self : Long_Integer);
   pragma Export (C, Task_Completed, "__ada_task_completed");

   procedure Task_Abort (Task_Ptr : Long_Integer);
   pragma Export (C, Task_Abort, "__ada_task_abort");

   function Task_Self return Long_Integer;
   pragma Export (C, Task_Self, "__ada_task_self");

   function Task_Current_Id return Long_Integer;
   pragma Export (C, Task_Current_Id, "__ada_task_current_id");

   function Task_Id_Terminated (Task_Ptr : Long_Integer) return Boolean;
   pragma Export (C, Task_Id_Terminated, "__ada_task_id_terminated");

   function Task_Id_Callable (Task_Ptr : Long_Integer) return Boolean;
   pragma Export (C, Task_Id_Callable, "__ada_task_id_callable");

   procedure Task_Id_Abort (Task_Ptr : Long_Integer);
   pragma Export (C, Task_Id_Abort, "__ada_task_id_abort");

   function Task_Id_Image (Task_Ptr : Long_Integer; Out_Len : Long_Integer) return Long_Integer;
   pragma Export (C, Task_Id_Image, "__ada_task_id_image");

   function Task_Callable (Task_Ptr : Long_Integer) return Integer;
   pragma Export (C, Task_Callable, "__ada_task_callable");

   function Task_Terminated (Task_Ptr : Long_Integer) return Integer;
   pragma Export (C, Task_Terminated, "__ada_task_terminated");

   function Entry_Count (Task_Ptr : Long_Integer; Entry_Idx : Integer) return Integer;
   pragma Export (C, Entry_Count, "__ada_entry_count");

   -- Delays
   procedure Delay_Rel_Ns (Dur_Ns : Long_Integer);
   pragma Export (C, Delay_Rel_Ns, "__ada_delay_rel");

   procedure Delay_Until_Wall_Ns (Abs_Ns : Long_Integer);
   pragma Export (C, Delay_Until_Wall_Ns, "__ada_delay_until_wall");

   procedure Delay_Until_Mono_Ns (Abs_Ns : Long_Integer);
   pragma Export (C, Delay_Until_Mono_Ns, "__ada_delay_until_mono");

   -- Task Rendezvous & Selective Accept
   procedure Entry_Call (Target : Long_Integer; Entry_Idx : Integer; Params : Long_Integer);
   pragma Export (C, Entry_Call, "__ada_entry_call");

   function Entry_Call_Cond (Target : Long_Integer; Entry_Idx : Integer; Params : Long_Integer) return Integer;
   pragma Export (C, Entry_Call_Cond, "__ada_entry_call_cond");

   function Entry_Call_Timed (Target : Long_Integer; Entry_Idx : Integer; Params : Long_Integer; Delay_Ns : Long_Integer) return Integer;
   pragma Export (C, Entry_Call_Timed, "__ada_entry_call_timed");

   function Accept_Begin (Self : Long_Integer; Entry_Idx : Integer; Params_Out : Long_Integer) return Long_Integer;
   pragma Export (C, Accept_Begin, "__ada_accept_begin");

   procedure Accept_End (Self : Long_Integer; Call_Ptr : Long_Integer; Raised_Exc : Long_Integer);
   pragma Export (C, Accept_End, "__ada_accept_end");

   procedure Accept_End_Requeue
     (Self, Call_Ptr : Long_Integer;
      Target_Kind    : Integer;
      Target_Handle  : Long_Integer;
      Target_Idx     : Integer;
      With_Abort     : Integer);
   pragma Export (C, Accept_End_Requeue, "__ada_accept_end_requeue");

   function Select_Wait
     (Self          : Long_Integer;
      N_Alts        : Integer;
      Alt_Kinds     : Long_Integer;
      Entry_Indices : Long_Integer;
      Delays_Ns     : Long_Integer;
      Has_Else      : Integer;
      Params_Out    : Long_Integer;
      Call_Out      : Long_Integer) return Integer;
   pragma Export (C, Select_Wait, "__ada_select_wait");

   -- Protected Objects (RM 9.4 - 9.5)
   function Prot_Create
     (Obj_Ptr     : Long_Integer;
      Num_Entries : Integer;
      Barrier_Tbl : Long_Integer;
      Body_Tbl    : Long_Integer) return Long_Integer;
   pragma Export (C, Prot_Create, "__ada_prot_create");

   procedure Prot_Lock (Hdr : Long_Integer);
   pragma Export (C, Prot_Lock, "__ada_prot_lock");

   procedure Prot_Unlock (Hdr : Long_Integer);
   pragma Export (C, Prot_Unlock, "__ada_prot_unlock");

   procedure Prot_Unlock_And_Service (Hdr : Long_Integer);
   pragma Export (C, Prot_Unlock_And_Service, "__ada_prot_unlock_service");

   procedure Prot_Entry_Call (Hdr : Long_Integer; Entry_Idx : Integer; Pkt : Long_Integer);
   pragma Export (C, Prot_Entry_Call, "__ada_prot_entry_call");

   function Prot_Entry_Call_Cond (Hdr : Long_Integer; Entry_Idx : Integer; Pkt : Long_Integer) return Integer;
   pragma Export (C, Prot_Entry_Call_Cond, "__ada_prot_entry_call_cond");

   function Prot_Entry_Call_Timed (Hdr : Long_Integer; Entry_Idx : Integer; Pkt : Long_Integer; Delay_Ns : Long_Integer) return Integer;
   pragma Export (C, Prot_Entry_Call_Timed, "__ada_prot_entry_call_timed");

   function Prot_Entry_Count (Hdr : Long_Integer; Entry_Idx : Integer) return Integer;
   pragma Export (C, Prot_Entry_Count, "__ada_prot_entry_count");

   procedure Prot_Requeue (Target_Hdr : Long_Integer; Target_Idx : Integer; With_Abort : Integer);
   pragma Export (C, Prot_Requeue, "__ada_prot_requeue");

   procedure Prot_Requeue_Ex
     (Target_Kind   : Integer;
      Target_Handle : Long_Integer;
      Target_Idx    : Integer;
      With_Abort    : Integer);
   pragma Export (C, Prot_Requeue_Ex, "__ada_prot_requeue_ex");

   -- Cooperative Asynchronous Transfer of Control (RM 9.7.4)
   function Atc_Delay_Enter (Dur_Ns : Long_Integer) return Long_Integer;
   pragma Export (C, Atc_Delay_Enter, "__ada_atc_delay_enter");

   function Atc_Entry_Enter
     (Target_Kind : Integer;
      Target      : Long_Integer;
      Entry_Idx   : Integer;
      Pkt         : Long_Integer) return Long_Integer;
   pragma Export (C, Atc_Entry_Enter, "__ada_atc_entry_enter");

   function Atc_Leave (Atc : Long_Integer) return Integer;
   pragma Export (C, Atc_Leave, "__ada_atc_leave");

   procedure Atc_Check;
   pragma Export (C, Atc_Check, "__ada_atc_check");

end Ada95_Rt_Conc;
