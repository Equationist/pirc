-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 83 Chapter 9 Tasking Runtime Specification (replaces ada_task.c).
-- Implements tasks, activation, masters, distributed quiescence/termination,
-- entries, selective wait, conditional/timed entry calls, delay, priorities,
-- and abort propagation on top of the shared PIR PAL (Ada_Rt_Sys).
-- Directly exports C-ABI @__ada_* symbols via pragma Export.

package Ada_Rt_Task is

   procedure Set_Main_Priority (Prio : Integer);
   pragma Export (C, Set_Main_Priority, "__ada_set_main_priority");

   function Global_Master return Long_Integer;
   pragma Export (C, Global_Master, "__ada_global_master");

   function Get_Active_Master return Long_Integer;
   pragma Export (C, Get_Active_Master, "__ada_get_active_master");

   function Set_Active_Master (M : Long_Integer) return Long_Integer;
   pragma Export (C, Set_Active_Master, "__ada_set_active_master");

   function Task_Self return Long_Integer;
   pragma Export (C, Task_Self, "__ada_task_self");

   procedure Check_Abort;
   pragma Export (C, Check_Abort, "__ada_check_abort");

   procedure Task_Thread_Trampoline (Arg : Long_Integer);
   pragma Export (C, Task_Thread_Trampoline, "__ada_task_thread_cb");

   function Master_Enter return Long_Integer;
   pragma Export (C, Master_Enter, "__ada_master_enter");

   procedure Task_Set_Elab_Flag (Task_Ptr : Long_Integer; Flag : Long_Integer);
   pragma Export (C, Task_Set_Elab_Flag, "__ada_task_set_elab_flag");

   procedure Task_Set_Group (Task_Ptr : Long_Integer; Gid : Long_Integer);
   pragma Export (C, Task_Set_Group, "__ada_task_set_group");

   procedure Task_Set_Priority (Task_Ptr : Long_Integer; Prio : Integer);
   pragma Export (C, Task_Set_Priority, "__ada_task_set_priority");

   procedure Task_Set_Stack_Size (Task_Ptr : Long_Integer; Bytes : Long_Integer);
   pragma Export (C, Task_Set_Stack_Size, "__ada_task_set_stack_size");

   procedure Master_Activate_Group (Master_Ptr : Long_Integer; Gid : Long_Integer);
   pragma Export (C, Master_Activate_Group, "__ada_master_activate_group");

   procedure Master_Activate (Master_Ptr : Long_Integer);
   pragma Export (C, Master_Activate, "__ada_master_activate");

   procedure Master_Leave (Master_Ptr : Long_Integer);
   pragma Export (C, Master_Leave, "__ada_master_leave");

   procedure Master_Abort_Unactivated (Master_Ptr : Long_Integer);
   pragma Export (C, Master_Abort_Unactivated, "__ada_master_abort_unactivated");

   function Master_Mark (Master_Ptr : Long_Integer) return Long_Integer;
   pragma Export (C, Master_Mark, "__ada_master_mark");

   procedure Master_Activate_Since (Master_Ptr : Long_Integer; Mark : Long_Integer);
   pragma Export (C, Master_Activate_Since, "__ada_master_activate_since");

   procedure Master_Abort_Since (Master_Ptr : Long_Integer; Mark : Long_Integer);
   pragma Export (C, Master_Abort_Since, "__ada_master_abort_since");

   procedure Master_Set_Display (Master_Ptr : Long_Integer);
   pragma Export (C, Master_Set_Display, "__ada_master_set_display");

   function Task_Create
     (Master_Ptr : Long_Integer; Body_Fn : Long_Integer;
      Env : Long_Integer; Num_Entries : Integer) return Long_Integer;
   pragma Export (C, Task_Create, "__ada_task_create");

   function Task_Create_And_Activate
     (Master_Ptr : Long_Integer; Body_Fn : Long_Integer;
      Env : Long_Integer; Num_Entries : Integer) return Long_Integer;
   pragma Export (C, Task_Create_And_Activate, "__ada_task_create_and_activate");

   procedure Task_Activated (Self_Ptr : Long_Integer);
   pragma Export (C, Task_Activated, "__ada_task_activated");

   procedure Task_Activation_Failed (Self_Ptr : Long_Integer);
   pragma Export (C, Task_Activation_Failed, "__ada_task_activation_failed");

   procedure Task_Completed (Self_Ptr : Long_Integer);
   pragma Export (C, Task_Completed, "__ada_task_completed");

   procedure Task_Abort (Task_Ptr : Long_Integer);
   pragma Export (C, Task_Abort, "__ada_task_abort");

   procedure Task_Abort_List (Tasks : Long_Integer; Count : Integer);
   pragma Export (C, Task_Abort_List, "__ada_task_abort_list");

   function Task_Callable (Task_Ptr : Long_Integer) return Boolean;
   pragma Export (C, Task_Callable, "__ada_task_callable");

   function Task_Terminated (Task_Ptr : Long_Integer) return Boolean;
   pragma Export (C, Task_Terminated, "__ada_task_terminated");

   function Entry_Count (Task_Ptr : Long_Integer; Entry_Idx : Integer) return Integer;
   pragma Export (C, Entry_Count, "__ada_entry_count");

   procedure Delay_Ns (Duration_Ns : Long_Integer);
   pragma Export (C, Delay_Ns, "__ada_delay");

   procedure Entry_Call
     (Target_Ptr : Long_Integer; Entry_Idx : Integer; Params : Long_Integer);
   pragma Export (C, Entry_Call, "__ada_entry_call");

   function Entry_Call_Cond
     (Target_Ptr : Long_Integer; Entry_Idx : Integer; Params : Long_Integer)
      return Boolean;
   pragma Export (C, Entry_Call_Cond, "__ada_entry_call_cond");

   function Entry_Call_Timed
     (Target_Ptr : Long_Integer; Entry_Idx : Integer;
      Params : Long_Integer; Delay_Val : Long_Integer) return Boolean;
   pragma Export (C, Entry_Call_Timed, "__ada_entry_call_timed");

   function Accept_Begin
     (Self_Ptr : Long_Integer; Entry_Idx : Integer; Params_Out : Long_Integer)
      return Long_Integer;
   pragma Export (C, Accept_Begin, "__ada_accept_begin");

   procedure Accept_End
     (Self_Ptr : Long_Integer; Call_Ptr : Long_Integer; Raised_Exc : Long_Integer);
   pragma Export (C, Accept_End, "__ada_accept_end");

   function Select_Wait
     (Self_Ptr : Long_Integer; N_Alts : Integer;
      Alt_Kinds : Long_Integer; Entry_Indices : Long_Integer;
      Delays_Ns : Long_Integer; Has_Else : Integer;
      Params_Out : Long_Integer; Call_Out : Long_Integer) return Integer;
   pragma Export (C, Select_Wait, "__ada_select_wait");

end Ada_Rt_Task;
