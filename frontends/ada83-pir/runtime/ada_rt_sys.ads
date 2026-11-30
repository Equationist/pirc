-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Shared low-level bindings for the pure-Ada 83 runtime.
-- Imports:
--   1. Frontend-independent PIR PAL (Pir_Os_*, directly bound to __pir_os_* via pragma Import)
--   2. Platform-independent PIR primitives (Ada_Pir_*, implemented in ada_rt_pir.pir):
--      atomics, TLS, exception tags/raise, raw memory access, bit/unsigned/f64-bit ops,
--      and exact 128-bit arithmetic.

package Ada_Rt_Sys is

   -- 8-bit unsigned byte type (i8 zeroext in C ABI; full 0..255 range unlike 7-bit Ada 83 Character)
   type U8_Byte is range 0 .. 255;
   for U8_Byte'Size use 8;

   -- Canonical PIR PAL file open flags (bitmask, untyped named numbers -> zero elab)
   PIR_O_RDONLY : constant := 1;
   PIR_O_WRONLY : constant := 2;
   PIR_O_RDWR   : constant := 4;
   PIR_O_CREAT  : constant := 8;
   PIR_O_TRUNC  : constant := 16;
   PIR_O_APPEND : constant := 32;
   PIR_O_EXCL   : constant := 64;

   -- Canonical PIR PAL seek origins
   PIR_SEEK_SET : constant := 0;
   PIR_SEEK_CUR : constant := 1;
   PIR_SEEK_END : constant := 2;

   -- Canonical PIR PAL standard file descriptors
   PIR_FD_STDIN  : constant := 0;
   PIR_FD_STDOUT : constant := 1;
   PIR_FD_STDERR : constant := 2;

   -- Canonical PIR PAL error codes
   PIR_OK           : constant := 0;
   PIR_ERR_GENERIC  : constant := -1;
   PIR_ERR_NOENT    : constant := -2;
   PIR_ERR_EXIST    : constant := -3;
   PIR_ERR_ACCES    : constant := -4;
   PIR_ERR_ISDIR    : constant := -5;
   PIR_ERR_TIMEDOUT : constant := -6;
   PIR_ERR_NOMEM    : constant := -7;
   PIR_ERR_INVAL    : constant := -8;
   PIR_ERR_INTR     : constant := -9;
   PIR_ERR_RANGE    : constant := -10;

   -- Predefined Ada exception IDs (mapped to @__ada_exc_* in ada_rt_pir.pir)
   EXC_CONSTRAINT_ERROR : constant := 0;
   EXC_NUMERIC_ERROR    : constant := 1;
   EXC_PROGRAM_ERROR    : constant := 2;
   EXC_STORAGE_ERROR    : constant := 3;
   EXC_TASKING_ERROR    : constant := 4;
   EXC_STATUS_ERROR     : constant := 5;
   EXC_MODE_ERROR       : constant := 6;
   EXC_NAME_ERROR       : constant := 7;
   EXC_USE_ERROR        : constant := 8;
   EXC_DEVICE_ERROR     : constant := 9;
   EXC_END_ERROR        : constant := 10;
   EXC_DATA_ERROR       : constant := 11;
   EXC_LAYOUT_ERROR     : constant := 12;
   EXC_TIME_ERROR       : constant := 13;

   -- Per-thread TLS slot indices (stored in PIR tls array)
   TLS_SS_CUR        : constant := 0;
   TLS_IO_HELD_MTX   : constant := 1;
   TLS_IO_HELD_DEPTH : constant := 2;
   TLS_CURRENT_TASK  : constant := 3;
   TLS_TASK_ALT_STK  : constant := 4;
   TLS_ACTIVE_MASTER : constant := 5;
   TLS_ALLOC_SP      : constant := 6;

   -- =========================================================================
   -- PIR PAL Bindings (direct C-ABI imports of __pir_os_*)
   -- =========================================================================

   function Pir_Os_Alloc (Size : Long_Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Alloc, "__pir_os_alloc");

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

   function Pir_Os_Fd_Truncate (Fd : Integer; Size : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Fd_Truncate, "__pir_os_fd_truncate");

   function Pir_Os_Fd_Flush (Fd : Integer) return Integer;
   pragma Import (C, Pir_Os_Fd_Flush, "__pir_os_fd_flush");

   function Pir_Os_Fd_Isatty (Fd : Integer) return Integer;
   pragma Import (C, Pir_Os_Fd_Isatty, "__pir_os_fd_isatty");

   function Pir_Os_Path_Unlink (Path : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Path_Unlink, "__pir_os_path_unlink");

   function Pir_Os_Temp_Open (Out_Path : Long_Integer; Out_Cap : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Temp_Open, "__pir_os_temp_open");

   function Pir_Os_Getcwd (Out_Buf : Long_Integer; Out_Cap : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Getcwd, "__pir_os_getcwd");

   function Pir_Os_Getenv (Name : Long_Integer; Out_Buf : Long_Integer; Out_Cap : Long_Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Getenv, "__pir_os_getenv");

   function Pir_Os_Atexit (Fn : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Atexit, "__pir_os_atexit");

   procedure Pir_Os_Exit (Code : Integer);
   pragma Import (C, Pir_Os_Exit, "__pir_os_exit");

   procedure Pir_Os_Abort;
   pragma Import (C, Pir_Os_Abort, "__pir_os_abort");

   function Pir_Os_Mutex_New (Recursive : Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Mutex_New, "__pir_os_mutex_new");

   procedure Pir_Os_Mutex_Free (Mtx : Long_Integer);
   pragma Import (C, Pir_Os_Mutex_Free, "__pir_os_mutex_free");

   procedure Pir_Os_Mutex_Lock (Mtx : Long_Integer);
   pragma Import (C, Pir_Os_Mutex_Lock, "__pir_os_mutex_lock");

   function Pir_Os_Mutex_Trylock (Mtx : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Mutex_Trylock, "__pir_os_mutex_trylock");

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

   procedure Pir_Os_Cond_Signal (Cv : Long_Integer);
   pragma Import (C, Pir_Os_Cond_Signal, "__pir_os_cond_signal");

   procedure Pir_Os_Cond_Broadcast (Cv : Long_Integer);
   pragma Import (C, Pir_Os_Cond_Broadcast, "__pir_os_cond_broadcast");

   function Pir_Os_Thread_Spawn (Fn : Long_Integer; Arg : Long_Integer; Stack_Size : Long_Integer; Priority : Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Thread_Spawn, "__pir_os_thread_spawn");

   function Pir_Os_Thread_Join (Thr : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Thread_Join, "__pir_os_thread_join");

   function Pir_Os_Thread_Detach (Thr : Long_Integer) return Integer;
   pragma Import (C, Pir_Os_Thread_Detach, "__pir_os_thread_detach");

   procedure Pir_Os_Thread_Yield;
   pragma Import (C, Pir_Os_Thread_Yield, "__pir_os_thread_yield");

   procedure Pir_Os_Thread_Exit;
   pragma Import (C, Pir_Os_Thread_Exit, "__pir_os_thread_exit");

   function Pir_Os_Thread_Set_Prio (Prio : Integer) return Integer;
   pragma Import (C, Pir_Os_Thread_Set_Prio, "__pir_os_thread_set_prio");

   function Pir_Os_Thread_Prio_Push (Prio : Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Thread_Prio_Push, "__pir_os_thread_prio_push");

   procedure Pir_Os_Thread_Prio_Pop (Token : Long_Integer);
   pragma Import (C, Pir_Os_Thread_Prio_Pop, "__pir_os_thread_prio_pop");

   function Pir_Os_Tls_Key_New (Dtor : Long_Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Tls_Key_New, "__pir_os_tls_key_new");

   procedure Pir_Os_Tls_Key_Set (Key : Long_Integer; Val : Long_Integer);
   pragma Import (C, Pir_Os_Tls_Key_Set, "__pir_os_tls_key_set");

   function Pir_Os_Tls_Key_Get (Key : Long_Integer) return Long_Integer;
   pragma Import (C, Pir_Os_Tls_Key_Get, "__pir_os_tls_key_get");

   procedure Pir_Os_Set_Stack_Overflow_Tag (Tag : Long_Integer);
   pragma Import (C, Pir_Os_Set_Stack_Overflow_Tag, "__pir_os_set_stack_overflow_tag");

   function Pir_Os_Stack_Guard_Install return Long_Integer;
   pragma Import (C, Pir_Os_Stack_Guard_Install, "__pir_os_stack_guard_install");

   procedure Pir_Os_Stack_Guard_Uninstall (Token : Long_Integer);
   pragma Import (C, Pir_Os_Stack_Guard_Uninstall, "__pir_os_stack_guard_uninstall");

   -- =========================================================================
   -- Platform-Independent PIR Primitives (ada_rt_pir.pir)
   -- =========================================================================

   function Ada_Pir_Exc_Tag (Id : Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Exc_Tag);

   procedure Ada_Pir_Raise_Id (Id : Integer);
   pragma Interface (C, Ada_Pir_Raise_Id);

   procedure Ada_Pir_Raise_Tag (Tag : Long_Integer);
   pragma Interface (C, Ada_Pir_Raise_Tag);

   -- Atomics & fences
   function Ada_Pir_Atomic_Load_I32 (Addr : Long_Integer) return Integer;
   pragma Interface (C, Ada_Pir_Atomic_Load_I32);

   procedure Ada_Pir_Atomic_Store_I32 (Addr : Long_Integer; Val : Integer);
   pragma Interface (C, Ada_Pir_Atomic_Store_I32);

   function Ada_Pir_Atomic_Cas_I32 (Addr : Long_Integer; Expected : Integer; Desired : Integer) return Integer;
   pragma Interface (C, Ada_Pir_Atomic_Cas_I32);

   function Ada_Pir_Atomic_Add_I32 (Addr : Long_Integer; Delta_V : Integer) return Integer;
   pragma Interface (C, Ada_Pir_Atomic_Add_I32);

   function Ada_Pir_Atomic_Sub_I32 (Addr : Long_Integer; Delta_V : Integer) return Integer;
   pragma Interface (C, Ada_Pir_Atomic_Sub_I32);

   function Ada_Pir_Atomic_Load_I64 (Addr : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Atomic_Load_I64);

   procedure Ada_Pir_Atomic_Store_I64 (Addr : Long_Integer; Val : Long_Integer);
   pragma Interface (C, Ada_Pir_Atomic_Store_I64);

   function Ada_Pir_Atomic_Cas_I64 (Addr : Long_Integer; Expected : Long_Integer; Desired : Long_Integer) return Integer;
   pragma Interface (C, Ada_Pir_Atomic_Cas_I64);

   function Ada_Pir_Atomic_Xchg_I64 (Addr : Long_Integer; Val : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Atomic_Xchg_I64);

   function Ada_Pir_Atomic_Add_I64 (Addr : Long_Integer; Delta_V : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Atomic_Add_I64);

   function Ada_Pir_Atomic_Sub_I64 (Addr : Long_Integer; Delta_V : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Atomic_Sub_I64);

   procedure Ada_Pir_Fence;
   pragma Interface (C, Ada_Pir_Fence);

   -- TLS slots
   function Ada_Pir_Tls_Get (Slot : Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Tls_Get);

   procedure Ada_Pir_Tls_Set (Slot : Integer; Val : Long_Integer);
   pragma Interface (C, Ada_Pir_Tls_Set);

   function Ada_Pir_Tls_Alloc_Buf return Long_Integer;
   pragma Interface (C, Ada_Pir_Tls_Alloc_Buf);

   -- Raw memory access
   function Ada_Pir_Load_U8 (Addr : Long_Integer) return Integer;
   pragma Interface (C, Ada_Pir_Load_U8);

   procedure Ada_Pir_Store_U8 (Addr : Long_Integer; Val : Integer);
   pragma Interface (C, Ada_Pir_Store_U8);

   function Ada_Pir_Load_I32 (Addr : Long_Integer) return Integer;
   pragma Interface (C, Ada_Pir_Load_I32);

   procedure Ada_Pir_Store_I32 (Addr : Long_Integer; Val : Integer);
   pragma Interface (C, Ada_Pir_Store_I32);

   function Ada_Pir_Load_I64 (Addr : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Load_I64);

   procedure Ada_Pir_Store_I64 (Addr : Long_Integer; Val : Long_Integer);
   pragma Interface (C, Ada_Pir_Store_I64);

   function Ada_Pir_Load_F64 (Addr : Long_Integer) return Long_Float;
   pragma Interface (C, Ada_Pir_Load_F64);

   procedure Ada_Pir_Store_F64 (Addr : Long_Integer; Val : Long_Float);
   pragma Interface (C, Ada_Pir_Store_F64);

   procedure Ada_Pir_Memcpy (Dst : Long_Integer; Src : Long_Integer; Len : Long_Integer);
   pragma Interface (C, Ada_Pir_Memcpy);

   procedure Ada_Pir_Memset (Dst : Long_Integer; Byte_V : Integer; Len : Long_Integer);
   pragma Interface (C, Ada_Pir_Memset);

   -- Bitwise, unsigned 64-bit, CLZ, and IEEE-754 bit reinterpretation
   function Ada_Pir_And64 (A : Long_Integer; B : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_And64);

   function Ada_Pir_Or64 (A : Long_Integer; B : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Or64);

   function Ada_Pir_Xor64 (A : Long_Integer; B : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Xor64);

   function Ada_Pir_Shl64 (A : Long_Integer; Shift : Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Shl64);

   function Ada_Pir_Shr64 (A : Long_Integer; Shift : Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_Shr64);

   function Ada_Pir_Clz64 (A : Long_Integer) return Integer;
   pragma Interface (C, Ada_Pir_Clz64);

   function Ada_Pir_F64_To_Bits (X : Long_Float) return Long_Integer;
   pragma Interface (C, Ada_Pir_F64_To_Bits);

   function Ada_Pir_Bits_To_F64 (Bits : Long_Integer) return Long_Float;
   pragma Interface (C, Ada_Pir_Bits_To_F64);

   function Ada_Pir_F32_To_Bits (X : Float) return Integer;
   pragma Interface (C, Ada_Pir_F32_To_Bits);

   function Ada_Pir_U64_Div (A : Long_Integer; B : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_U64_Div);

   function Ada_Pir_U64_Rem (A : Long_Integer; B : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_U64_Rem);

   function Ada_Pir_U64_Lt (A : Long_Integer; B : Long_Integer) return Integer;
   pragma Interface (C, Ada_Pir_U64_Lt);

   function Ada_Pir_U64_Le (A : Long_Integer; B : Long_Integer) return Integer;
   pragma Interface (C, Ada_Pir_U64_Le);

   function Ada_Pir_U64_To_F64 (A : Long_Integer) return Long_Float;
   pragma Interface (C, Ada_Pir_U64_To_F64);

   function Ada_Pir_I64_Mul_Wrap (A : Long_Integer; B : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_I64_Mul_Wrap);

   function Ada_Pir_I64_Add_Wrap (A : Long_Integer; B : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_I64_Add_Wrap);

   function Ada_Pir_I64_Sub_Wrap (A : Long_Integer; B : Long_Integer) return Long_Integer;
   pragma Interface (C, Ada_Pir_I64_Sub_Wrap);

   -- Exact 128-bit arithmetic (backed by native PIR i128 lowering)
   procedure Ada_Pir_Mul_Ovf_I64
     (A, B : Long_Integer; Out_Prod : out Long_Integer; Out_Ovf : out Integer);
   pragma Interface (C, Ada_Pir_Mul_Ovf_I64);

   procedure Ada_Pir_Add_I128_Range
     (A, B, Lo, Hi : Long_Integer; Out_Res : out Long_Integer; Out_Ok : out Integer);
   pragma Interface (C, Ada_Pir_Add_I128_Range);

   procedure Ada_Pir_Sub_I128_Range
     (A, B, Lo, Hi : Long_Integer; Out_Res : out Long_Integer; Out_Ok : out Integer);
   pragma Interface (C, Ada_Pir_Sub_I128_Range);

   procedure Ada_Pir_U128_Mul (A : Long_Integer; B : Long_Integer; Out_Lo : out Long_Integer; Out_Hi : out Long_Integer);
   pragma Interface (C, Ada_Pir_U128_Mul);

   procedure Ada_Pir_U128_Add (Alo : Long_Integer; Ahi : Long_Integer; Blo : Long_Integer; Bhi : Long_Integer; Out_Lo : out Long_Integer; Out_Hi : out Long_Integer);
   pragma Interface (C, Ada_Pir_U128_Add);

   procedure Ada_Pir_U128_Divmod
     (Nlo, Nhi, Dlo, Dhi : Long_Integer;
      Out_Qlo, Out_Qhi, Out_Rlo, Out_Rhi : out Long_Integer);
   pragma Interface (C, Ada_Pir_U128_Divmod);

   function Ada_Pir_U128_Ge (Alo : Long_Integer; Ahi : Long_Integer; Blo : Long_Integer; Bhi : Long_Integer) return Integer;
   pragma Interface (C, Ada_Pir_U128_Ge);

   -- Indirect task body call
   procedure Ada_Pir_Call_Task_Body (Fn : Long_Integer; Env : Long_Integer; Self_Task : Long_Integer);
   pragma Interface (C, Ada_Pir_Call_Task_Body);

end Ada_Rt_Sys;
