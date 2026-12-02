-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Low-level PIR PAL (__pir_os_*) and PIR primitive (ada_pir_*) imports for
-- the pure-Ada 95 runtime.

package Ada95_Rt_Sys is

   type U8 is mod 2**8;
   for U8'Size use 8;

   -- Canonical PIR PAL constants (docs/PAL.md)
   PIR_O_RDONLY : constant := 1;
   PIR_O_WRONLY : constant := 2;
   PIR_O_RDWR   : constant := 4;
   PIR_O_CREAT  : constant := 8;
   PIR_O_TRUNC  : constant := 16;
   PIR_O_APPEND : constant := 32;

   PIR_SEEK_SET : constant := 0;
   PIR_SEEK_CUR : constant := 1;
   PIR_SEEK_END : constant := 2;

   PIR_FD_STDIN  : constant := 0;
   PIR_FD_STDOUT : constant := 1;
   PIR_FD_STDERR : constant := 2;

   PIR_OK           : constant := 0;
   PIR_ERR_NOENT    : constant := -2;
   PIR_ERR_TIMEDOUT : constant := -6;
   PIR_ERR_INTR     : constant := -9;

   -- Predefined Ada 95 exception IDs (matching ada95_rt_pir.pir @__ada_exc_tbl)
   EXC_CONSTRAINT_ERROR  : constant := 0;
   EXC_NUMERIC_ERROR     : constant := 1;
   EXC_PROGRAM_ERROR     : constant := 2;
   EXC_STORAGE_ERROR     : constant := 3;
   EXC_TASKING_ERROR     : constant := 4;
   EXC_STATUS_ERROR      : constant := 5;
   EXC_MODE_ERROR        : constant := 6;
   EXC_NAME_ERROR        : constant := 7;
   EXC_USE_ERROR         : constant := 8;
   EXC_DEVICE_ERROR      : constant := 9;
   EXC_END_ERROR         : constant := 10;
   EXC_DATA_ERROR        : constant := 11;
   EXC_LAYOUT_ERROR      : constant := 12;
   EXC_TIME_ERROR        : constant := 13;
   EXC_TAG_ERROR         : constant := 14;
   EXC_ARGUMENT_ERROR    : constant := 15;
   EXC_INDEX_ERROR       : constant := 16;
   EXC_LENGTH_ERROR      : constant := 17;
   EXC_PATTERN_ERROR     : constant := 18;
   EXC_TRANSLATION_ERROR : constant := 19;
   EXC_TERMINATOR_ERROR  : constant := 20;
   EXC_ABORT_SIGNAL      : constant := 21;

   -- TLS slots
   TLS_SS_CUR        : constant := 0;
   TLS_CURRENT_TASK  : constant := 1;
   TLS_ACTIVE_MASTER : constant := 2;
   TLS_FIN_HEAD      : constant := 3;
   TLS_EXIT_STATUS   : constant := 4;

   -- PIR PAL imports
   function Pir_Os_Alloc (Size : Long_Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Alloc, "__pir_os_alloc");

   function C_Aligned_Alloc (Align : Long_Integer; Size : Long_Integer) return Long_Integer;
   pragma Import (C, C_Aligned_Alloc, "aligned_alloc");

   function Pir_Os_Calloc (Count : Long_Integer; Size : Long_Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Calloc, "__pir_os_calloc");

   function Pir_Os_Realloc (Ptr : Long_Integer; New_Size : Long_Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Realloc, "__pir_os_realloc");

   procedure Pir_Os_Free (Ptr : Long_Integer);
   pragma Import (C, Pir_Os_Free, "__pir_os_free");

   function Pir_Os_Clock_Wall_Ns return Long_Integer;
   pragma Import (C, Pir_Os_Clock_Wall_Ns, "__pir_os_clock_wall_ns");

   function Pir_Os_Clock_Mono_Ns return Long_Integer;
   pragma Import (C, Pir_Os_Clock_Mono_Ns, "__pir_os_clock_mono_ns");

   procedure Pir_Os_Sleep_Ns (Ns : Long_Integer);
   pragma Import (C, Pir_Os_Sleep_Ns, "__pir_os_sleep_ns");

   function Pir_Os_Fd_Open (Path : Long_Integer; Flags : Integer; Mode : Integer) return Integer;
   pragma Import (C, Pir_Os_Fd_Open, "__pir_os_fd_open");

   function Pir_Os_Fd_Close (Fd : Integer) return Integer;
   pragma Import (C, Pir_Os_Fd_Close, "__pir_os_fd_close");

   function Pir_Os_Fd_Read (Fd : Integer; Buf : Long_Integer; Len : Long_Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Fd_Read, "__pir_os_fd_read");

   function Pir_Os_Fd_Write (Fd : Integer; Buf : Long_Integer; Len : Long_Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Fd_Write, "__pir_os_fd_write");

   function Pir_Os_Fd_Seek (Fd : Integer; Offset : Long_Integer; Whence : Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Fd_Seek, "__pir_os_fd_seek");

   function Pir_Os_Fd_Size (Fd : Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Fd_Size, "__pir_os_fd_size");

   function Pir_Os_Fd_Flush (Fd : Integer) return Integer;
   pragma Import (C, Pir_Os_Fd_Flush, "__pir_os_fd_flush");

   function Pir_Os_Path_Unlink (Path : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Path_Unlink, "__pir_os_path_unlink");

   function Pir_Os_Temp_Open (Out_Path : Long_Integer; Out_Cap : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Temp_Open, "__pir_os_temp_open");

   function Pir_Os_Mutex_New (Recursive : Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Mutex_New, "__pir_os_mutex_new");

   procedure Pir_Os_Mutex_Free (Mtx : Long_Integer);
   pragma Import (C, Pir_Os_Mutex_Free, "__pir_os_mutex_free");

   procedure Pir_Os_Mutex_Lock (Mtx : Long_Integer);
   pragma Import (C, Pir_Os_Mutex_Lock, "__pir_os_mutex_lock");

   procedure Pir_Os_Mutex_Unlock (Mtx : Long_Integer);
   pragma Import (C, Pir_Os_Mutex_Unlock, "__pir_os_mutex_unlock");

   function Pir_Os_Cond_New return Long_Integer;
   pragma Import (C, Pir_Os_Cond_New, "__pir_os_cond_new");

   procedure Pir_Os_Cond_Free (Cv : Long_Integer);
   pragma Import (C, Pir_Os_Cond_Free, "__pir_os_cond_free");

   procedure Pir_Os_Cond_Wait (Cv : Long_Integer; Mtx : Long_Integer);
   pragma Import (C, Pir_Os_Cond_Wait, "__pir_os_cond_wait");

   function Pir_Os_Cond_Timedwait_Ns (Cv : Long_Integer; Mtx : Long_Integer; Rel_Ns : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Cond_Timedwait_Ns, "__pir_os_cond_timedwait_ns");

   procedure Pir_Os_Cond_Broadcast (Cv : Long_Integer);
   pragma Import (C, Pir_Os_Cond_Broadcast, "__pir_os_cond_broadcast");

   function Pir_Os_Thread_Spawn (Fn : Long_Integer; Arg : Long_Integer; Stack_Size : Long_Integer; Priority : Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Thread_Spawn, "__pir_os_thread_spawn");

   function Pir_Os_Thread_Join (Thr : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Thread_Join, "__pir_os_thread_join");

   procedure Pir_Os_Thread_Yield;
   pragma Import (C, Pir_Os_Thread_Yield, "__pir_os_thread_yield");

   -- PIR primitive imports (ada95_rt_pir.pir)
   function Ada_Pir_Exc_Tag (Id : Integer) return Long_Integer;
   pragma Import (C, Ada_Pir_Exc_Tag, "ada_pir_exc_tag");

   procedure Ada_Pir_Raise_Id (Id : Integer);
   pragma Import (C, Ada_Pir_Raise_Id, "ada_pir_raise_id");

   procedure Ada_Pir_Raise_Occ (Occ : Long_Integer);
   pragma Import (C, Ada_Pir_Raise_Occ, "ada_pir_raise_occ");

   function Ada_Pir_Tls_Get (Slot : Integer) return Long_Integer;
   pragma Import (C, Ada_Pir_Tls_Get, "ada_pir_tls_get");

   procedure Ada_Pir_Tls_Set (Slot : Integer; Val : Long_Integer);
   pragma Import (C, Ada_Pir_Tls_Set, "ada_pir_tls_set");

   function Ada_Pir_Load_U8 (Addr : Long_Integer) return Integer;
   pragma Import (C, Ada_Pir_Load_U8, "ada_pir_load_u8");

   procedure Ada_Pir_Store_U8 (Addr : Long_Integer; Val : Integer);
   pragma Import (C, Ada_Pir_Store_U8, "ada_pir_store_u8");

   function Ada_Pir_Load_I32 (Addr : Long_Integer) return Integer;
   pragma Import (C, Ada_Pir_Load_I32, "ada_pir_load_i32");

   procedure Ada_Pir_Store_I32 (Addr : Long_Integer; Val : Integer);
   pragma Import (C, Ada_Pir_Store_I32, "ada_pir_store_i32");

   function Ada_Pir_Load_I64 (Addr : Long_Integer) return Long_Integer;
   pragma Import (C, Ada_Pir_Load_I64, "ada_pir_load_i64");

   procedure Ada_Pir_Store_I64 (Addr : Long_Integer; Val : Long_Integer);
   pragma Import (C, Ada_Pir_Store_I64, "ada_pir_store_i64");

   procedure Ada_Pir_Memcpy (Dst : Long_Integer; Src : Long_Integer; Len : Long_Integer);
   pragma Import (C, Ada_Pir_Memcpy, "ada_pir_memcpy");

   procedure Ada_Pir_Memset (Dst : Long_Integer; Byte_V : Integer; Len : Long_Integer);
   pragma Import (C, Ada_Pir_Memset, "ada_pir_memset");

   function Ada_Pir_Task_Trampoline_Addr return Long_Integer;
   pragma Import (C, Ada_Pir_Task_Trampoline_Addr, "ada_pir_task_trampoline_addr");

   procedure Ada_Pir_Call_Task_Body (Fn : Long_Integer; Env : Long_Integer; Self_Task : Long_Integer);
   pragma Import (C, Ada_Pir_Call_Task_Body, "ada_pir_call_task_body");

   procedure Ada_Pir_Call_Finalizer (Fn : Long_Integer; Obj : Long_Integer);
   pragma Import (C, Ada_Pir_Call_Finalizer, "ada_pir_call_finalizer");

   function Ada_Pir_Call_Prot_Barrier (Fn : Long_Integer; Obj : Long_Integer) return Integer;
   pragma Import (C, Ada_Pir_Call_Prot_Barrier, "ada_pir_call_prot_barrier");

   function Ada_Pir_Call_Prot_Entry (Fn : Long_Integer; Obj : Long_Integer; Pkt : Long_Integer) return Integer;
   pragma Import (C, Ada_Pir_Call_Prot_Entry, "ada_pir_call_prot_entry");

   function Ada_Pir_Call_Prot_Barrier_Idx (Fn : Long_Integer; Obj : Long_Integer; Idx : Integer) return Integer;
   pragma Import (C, Ada_Pir_Call_Prot_Barrier_Idx, "ada_pir_call_prot_barrier_idx");

   function Ada_Pir_Call_Prot_Entry_Idx
     (Fn : Long_Integer; Obj : Long_Integer; Pkt : Long_Integer; Idx : Integer; Exc_Out : Long_Integer) return Integer;
   pragma Import (C, Ada_Pir_Call_Prot_Entry_Idx, "ada_pir_call_prot_entry_idx");

   function Ada_Pir_Fptosi_I64 (X : Long_Float) return Long_Integer;
   pragma Import (C, Ada_Pir_Fptosi_I64, "ada_pir_fptosi_i64");

end Ada95_Rt_Sys;
