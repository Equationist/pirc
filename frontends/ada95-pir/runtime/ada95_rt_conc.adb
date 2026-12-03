-- Copyright (c) 2026 Ummon Karpe
-- SPDX-License-Identifier: BSD-3-Clause
--
-- Pure Ada 95 Chapter 9 Concurrency Runtime Implementation:
-- Tasks, Masters, Per-Entry FIFO Rendezvous, Selective Accept (guards, delay, terminate),
-- Real Timed & Conditional Entry Calls, Cross-Kind Requeue, Activation Error Propagation,
-- Task Discriminants, Abort & Cooperative ATC (select ... then abort),
-- and Protected Objects (mutex, condvar, indexed barriers/entries, exception trapping, E'Count).

with Ada95_Rt_Sys;  use Ada95_Rt_Sys;
with Ada95_Rt_Core; use Ada95_Rt_Core;

package body Ada95_Rt_Conc is

   -- =========================================================================
   -- Runtime Constants (ALL package-level constants MUST be named numbers!)
   -- =========================================================================

   EXC_OCC_SIZE : constant := 272;

   -- TLS slots (0..4 owned by Ada95_Rt_Sys; 7..15 owned by Ada95_Rt_Conc)
   TLS_ABORT_DEFER : constant := 7;  -- nesting depth of abort-deferred operations (RM 9.8)
   TLS_REQ_ACTIVE  : constant := 8;
   TLS_REQ_TARGET  : constant := 9;
   TLS_REQ_IDX     : constant := 10;
   TLS_REQ_KIND    : constant := 11; -- 0=task, 1=protected
   TLS_REQ_ABORT   : constant := 12; -- 0=no abort, 1=with abort
   TLS_ATC_TOP     : constant := 13; -- linked stack of active ATC frames
   TLS_MAIN_WAKE   : constant := 14; -- lazy { mtx, cv } for main thread (Task_Self = 0)
   TLS_EXC_SCRATCH : constant := 15; -- lazy 272-byte scratch buffer for Ada_Pir_Raise_Occ

   -- Unified Call_Node Layout (344 bytes) for both task & protected entry queues:
   --   off   0: next       (i64)
   --   off   8: params     (i64 / pkt ptr)
   --   off  16: done       (i32: 0=queued, 1=accepted, 2=done_ok, 3=done_exc,
   --                             4=requeued, 5=aborted/target_dead, 6=caller_aborted,
   --                             7=prot_prog_err, 8=cancelled_cond)
   --   off  20: req_kind   (i32: 0=task, 1=protected)
   --   off  24: req_target (i64)
   --   off  32: req_idx    (i32)
   --   off  36: req_abort  (i32)
   --   off  40: exc_occ    (272 bytes: 40..311)
   --   off 312: atc_ptr    (i64: optional ATC frame ptr for immediate trigger notification)
   --   off 320: abortable  (i32: 1=abortable, 0=requeued without abort)
   --   off 324: call_mode  (i32: 0=uncond, 1=cond, 2=timed)
   --   off 328: deadline   (i64: monotonic deadline ns for timed calls)
   --   off 336: req_ack    (i32: synchronous requeue handshake ack)
   --   off 340: pad        (i32)
   --   off 344: req_node   (i64: pre-enqueued target Call_Node for FIFO Prot->Task requeue)
   CN_OFF_NEXT       : constant := 0;
   CN_OFF_PARAMS     : constant := 8;
   CN_OFF_DONE       : constant := 16;
   CN_OFF_REQ_KIND   : constant := 20;
   CN_OFF_REQ_TARGET : constant := 24;
   CN_OFF_REQ_IDX    : constant := 32;
   CN_OFF_REQ_ABORT  : constant := 36;
   CN_OFF_EXC        : constant := 40;
   CN_OFF_ATC        : constant := 312;
   CN_OFF_ABORTABLE  : constant := 320;
   CN_OFF_CALL_MODE  : constant := 324;
   CN_OFF_DEADLINE   : constant := 328;
   CN_OFF_REQ_ACK    : constant := 336;
   CN_OFF_REQ_NODE   : constant := 344;
   CN_SIZE           : constant := 352;

   CALL_QUEUED          : constant := 0;
   CALL_ACCEPTED        : constant := 1;
   CALL_DONE_OK         : constant := 2;
   CALL_DONE_EXC        : constant := 3;
   CALL_REQUEUED        : constant := 4;
   CALL_ABORTED         : constant := 5;
   CALL_CANCELLED_ABORT : constant := 6;
   CALL_PROT_PROG_ERR   : constant := 7;
   CALL_CANCELLED_COND  : constant := 8;

   -- Protected Object Header Layout (64 bytes):
   --   off  0: mtx          (i64)
   --   off  8: cv           (i64)
   --   off 16: obj_ptr      (i64)
   --   off 24: num_entries  (i32)
   --   off 28: alloc_ne     (i32, >= 1)
   --   off 32: barrier_tbl  (i64 -> [num_entries x ptr])
   --   off 40: body_tbl     (i64 -> [num_entries x ptr])
   --   off 48: queues       (i64 -> [alloc_ne x EQ_SIZE])
   --   off 56: waiters      (i32: active threads waiting on cv)
   --   off 60: finalized    (i32: 1 once Prot_Destroy begins)
   PROT_OFF_MTX       : constant := 0;
   PROT_OFF_CV        : constant := 8;
   PROT_OFF_OBJ       : constant := 16;
   PROT_OFF_NE        : constant := 24;
   PROT_OFF_ALLOC_NE  : constant := 28;
   PROT_OFF_BTBL      : constant := 32;
   PROT_OFF_BODYT     : constant := 40;
   PROT_OFF_QUEUES    : constant := 48;
   PROT_OFF_WAITERS   : constant := 56;
   PROT_OFF_FINALIZED : constant := 60;
   PROT_SIZE          : constant := 64;

   -- Unified Entry Queue Header (24 bytes per entry, shared by tasks & protected objects):
   --   off  0: head  (i64)
   --   off  8: tail  (i64)
   --   off 16: count (i32)
   --   off 20: pad   (i32)
   EQ_OFF_HEAD  : constant := 0;
   EQ_OFF_TAIL  : constant := 8;
   EQ_OFF_COUNT : constant := 16;
   EQ_SIZE      : constant := 24;

   -- Master Record Layout (64 bytes):
   --   off  0: mtx              (i64)
   --   off  8: cv               (i64)
   --   off 16: task_head        (i64)
   --   off 24: total_count      (i32)
   --   off 28: completed_count  (i32)
   --   off 32: term_wait_count  (i32)
   --   off 36: master_completed (i32)
   --   off 40: should_terminate (i32)
   --   off 44: activated        (i32: 1 once Master_Activate has run on this master)
   --   off 48: parent_task      (i64: owning task TCB, or 0 for env/main)
   --   off 56: next_child_mst   (i64: next sibling master in parent_task's list)
   MST_OFF_MTX         : constant := 0;
   MST_OFF_CV          : constant := 8;
   MST_OFF_TASK_HEAD   : constant := 16;
   MST_OFF_TOTAL       : constant := 24;
   MST_OFF_COMPLETED   : constant := 28;
   MST_OFF_TERM_WAIT   : constant := 32;
   MST_OFF_COMPLETED_M : constant := 36;
   MST_OFF_SHOULD_TERM : constant := 40;
   MST_OFF_ACTIVATED   : constant := 44;
   MST_OFF_PARENT_TASK : constant := 48;
   MST_OFF_NEXT_CHILD  : constant := 56;
   MST_SIZE            : constant := 64;

   -- Task Control Block (TCB, 160 bytes):
   --   off   0: mtx           (i64)
   --   off   8: cv            (i64)
   --   off  16: body_fn       (i64, always /= 0 for real tasks)
   --   off  24: env           (i64)
   --   off  32: thread        (i64)
   --   off  40: next_in_mst   (i64)
   --   off  48: master        (i64)
   --   off  56: disc          (i64)
   --   off  64: queues        (i64 -> [alloc_ne x 24])
   --   off  72: open_arr      (i64 -> [alloc_ne x u8])
   --   off  80: alloc_ne      (i32, >= 1)
   --   off  84: num_entries   (i32)
   --   off  88: state         (i32: 0=created, 1=running, 2=terminated)
   --   off  92: activated     (i32)
   --   off  96: act_failed    (i32)
   --   off 100: abnormal      (i32: atomic 0/1)
   --   off 104: at_terminate  (i32)
   --   off 108: term_now      (i32)
   --   off 112: cur_call_kind (i32: 0=none, 1=task, 2=prot)
   --   off 116: cur_call_idx  (i32)
   --   off 120: cur_call_tgt  (i64)
   --   off 128: cur_call_node (i64)
   --   off 136: child_mst     (i64: head of active child masters created by this task)
   --   off 144: cur_call_abt  (i32: 1=abortable, 0=abort-deferred requeue)
   --   off 148: in_mst_leave  (i32: 1 while blocked in Master_Leave)
   --   off 152: body_done     (i32: atomic 1 once task body completed, waiting for dependents)
   --   off 156: sig_busy      (i32: in-flight ATC cur_call_tgt broadcast counter)
   --   off 160: elab_flag     (i64: optional ptr to local task type ABE flag byte)
   TCB_OFF_MTX           : constant := 0;
   TCB_OFF_CV            : constant := 8;
   TCB_OFF_BODY_FN       : constant := 16;
   TCB_OFF_ENV           : constant := 24;
   TCB_OFF_THREAD        : constant := 32;
   TCB_OFF_NEXT_IN_MST   : constant := 40;
   TCB_OFF_MASTER        : constant := 48;
   TCB_OFF_DISC          : constant := 56;
   TCB_OFF_QUEUES        : constant := 64;
   TCB_OFF_OPEN_ARR      : constant := 72;
   TCB_OFF_ALLOC_NE      : constant := 80;
   TCB_OFF_NUM_ENTRIES   : constant := 84;
   TCB_OFF_STATE         : constant := 88;
   TCB_OFF_ACTIVATED     : constant := 92;
   TCB_OFF_ACT_FAILED    : constant := 96;
   TCB_OFF_ABNORMAL      : constant := 100;
   TCB_OFF_AT_TERM       : constant := 104;
   TCB_OFF_TERM_NOW      : constant := 108;
   TCB_OFF_CUR_CALL_KIND : constant := 112;
   TCB_OFF_CUR_CALL_IDX  : constant := 116;
   TCB_OFF_CUR_CALL_TGT  : constant := 120;
   TCB_OFF_CUR_CALL_NODE : constant := 128;
   TCB_OFF_CHILD_MST     : constant := 136;
   TCB_OFF_CUR_CALL_ABT  : constant := 144;
   TCB_OFF_IN_MST_LEAVE  : constant := 148;
   TCB_OFF_BODY_DONE     : constant := 152;
   TCB_OFF_SIG_BUSY      : constant := 156;
   TCB_OFF_ELAB_FLAG     : constant := 160;
   TCB_SIZE              : constant := 168;

   -- Main-thread lazy Wake_Rec layout (32 bytes, stored in TLS_MAIN_WAKE):
   --   off  0: mtx          (i64)
   --   off  8: cv           (i64)
   --   off 16: cur_call_tgt (i64)
   --   off 24: sig_busy     (i32)
   MW_OFF_TGT      : constant := 16;
   MW_OFF_SIG_BUSY : constant := 24;
   MW_SIZE         : constant := 32;

   -- Cooperative ATC Frame Layout (408 bytes):
   --   off   0: wake_mtx   (i64)
   --   off   8: wake_cv    (i64)
   --   off  16: zero_fn    (i64: ALWAYS 0, distinguishes ATC helper from TCB in Task_Trampoline)
   --   off  24: magic      (i64: ATC_MAGIC)
   --   off  32: prev       (i64: previous frame on TLS_ATC_TOP stack)
   --   off  40: deadline   (i64: monotonic deadline ns for delay-ATC)
   --   off  48: kind       (i32: 0=delay, 1=entry)
   --   off  52: triggered  (i32: atomic 0/1)
   --   off  56: cancelled  (i32: atomic 0/1)
   --   off  60: tgt_kind   (i32: 0=task, 1=prot)
   --   off  64: target     (i64, guarded by wake_mtx)
   --   off  72: entry_idx  (i32)
   --   off  76: pad        (i32)
   --   off  80: pkt        (i64)
   --   off  88: thread     (i64)
   --   off  96: exc_kind   (i32: 0=none, 1=occ, 2=tasking_error, 3=program_error)
   --   off 100: queued     (i32: atomic 0/1: set once initial entry call is queued/resolved)
   --   off 104: exc_occ    (272 bytes: 104..375)
   --   off 376: owner_task (i64: Task_Self of owning thread, or 0 for main thread)
   --   off 384: wake_rec   (i64: owner TCB or TLS_MAIN_WAKE record)
   --   off 392: sig_busy   (i32: in-flight Atc_Cleanup_Common target broadcast counter)
   --   off 396: pad2       (i32)
   --   off 400: pre_node   (i64: Call_Node pre-enqueued under target lock by Atc_Entry_Enter)
   ATC_OFF_WAKE_MTX   : constant := 0;
   ATC_OFF_WAKE_CV    : constant := 8;
   ATC_OFF_ZERO_FN    : constant := 16;
   ATC_OFF_MAGIC      : constant := 24;
   ATC_OFF_PREV       : constant := 32;
   ATC_OFF_DEADLINE   : constant := 40;
   ATC_OFF_KIND       : constant := 48;
   ATC_OFF_TRIGGERED  : constant := 52;
   ATC_OFF_CANCELLED  : constant := 56;
   ATC_OFF_TGT_KIND   : constant := 60;
   ATC_OFF_TARGET     : constant := 64;
   ATC_OFF_ENTRY_IDX  : constant := 72;
   ATC_OFF_PKT        : constant := 80;
   ATC_OFF_THREAD     : constant := 88;
   ATC_OFF_EXC_KIND   : constant := 96;
   ATC_OFF_QUEUED     : constant := 100;
   ATC_OFF_EXC        : constant := 104;
   ATC_OFF_OWNER_TASK : constant := 376;
   ATC_OFF_WAKE_REC   : constant := 384;
   ATC_OFF_SIG_BUSY   : constant := 392;
   ATC_OFF_PRE_NODE   : constant := 400;
   ATC_SIZE           : constant := 408;
   ATC_MAGIC          : constant := 1096041299;

   -- Private imports for PIR atomic & stack-guard helpers
   function Atomic_Load_I32 (Addr : Long_Integer) return Integer;
   pragma Import (C, Atomic_Load_I32, "ada_pir_atomic_load_i32");

   procedure Atomic_Store_I32 (Addr : Long_Integer; Val : Integer);
   pragma Import (C, Atomic_Store_I32, "ada_pir_atomic_store_i32");

   function Pir_Os_Stack_Guard_Install return Long_Integer;
   pragma Import (C, Pir_Os_Stack_Guard_Install, "__pir_os_stack_guard_install");

   procedure Pir_Os_Stack_Guard_Uninstall (Token : Long_Integer);
   pragma Import (C, Pir_Os_Stack_Guard_Uninstall, "__pir_os_stack_guard_uninstall");

   -- Lazily initialized global environment master & main-task sentinel (guarded by RT_MTX_CONC)
   Env_Master_Ptr    : Long_Integer := 0;
   Env_Task_Sentinel : Long_Integer := 0;

   -- =========================================================================
   -- Common Low-Level Helpers
   -- =========================================================================

   function Get_Tls_Exc_Scratch return Long_Integer is
      Buf : Long_Integer := Ada_Pir_Tls_Get (TLS_EXC_SCRATCH);
   begin
      if Buf = 0 then
         Buf := Alloc_Addr (EXC_OCC_SIZE);
         Ada_Pir_Tls_Set (TLS_EXC_SCRATCH, Buf);
      end if;
      return Buf;
   end Get_Tls_Exc_Scratch;

   -- Returns a record whose off 0 = mtx and off 8 = cv for the current thread.
   -- For task threads this is Task_Self; for the main thread it is a lazy 32-byte record.
   function Get_Thread_Wake_Rec return Long_Integer is
      Self : constant Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      W    : Long_Integer;
   begin
      if Self /= 0 then
         return Self;
      end if;
      W := Ada_Pir_Tls_Get (TLS_MAIN_WAKE);
      if W = 0 then
         W := Alloc_Addr (MW_SIZE);
         Ada_Pir_Store_I64 (W, Pir_Os_Mutex_New (0));
         Ada_Pir_Store_I64 (W + 8, Pir_Os_Cond_New);
         Ada_Pir_Store_I64 (W + MW_OFF_TGT, 0);
         Ada_Pir_Store_I32 (W + MW_OFF_SIG_BUSY, 0);
         Ada_Pir_Tls_Set (TLS_MAIN_WAKE, W);
      end if;
      return W;
   end Get_Thread_Wake_Rec;

   -- Shared abort & ATC check (RM 9.7.4 / 9.8).
   -- Sets Hit = True if Self is abnormal or any active ATC frame has triggered/expired
   -- (only when TLS_ABORT_DEFER = 0). Otherwise returns earliest pending delay-ATC deadline.
   procedure Check_Abort_Or_Atc
     (Self   : Long_Integer;
      Now    : Long_Integer;
      Hit    : out Boolean;
      Has_DL : out Boolean;
      Min_DL : out Long_Integer)
   is
      F  : Long_Integer;
      DL : Long_Integer;
   begin
      Hit    := False;
      Has_DL := False;
      Min_DL := 0;
      if Ada_Pir_Tls_Get (TLS_ABORT_DEFER) > 0 then
         return;
      end if;
      if Self /= 0 and then Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
         Hit := True;
         return;
      end if;
      F := Ada_Pir_Tls_Get (TLS_ATC_TOP);
      while F /= 0 loop
         if Atomic_Load_I32 (F + ATC_OFF_TRIGGERED) /= 0 then
            Hit := True;
            return;
         elsif Ada_Pir_Load_I32 (F + ATC_OFF_KIND) = 0 then
            DL := Ada_Pir_Load_I64 (F + ATC_OFF_DEADLINE);
            if Now >= DL then
               Atomic_Store_I32 (F + ATC_OFF_TRIGGERED, 1);
               Hit := True;
               return;
            elsif not Has_DL or else DL < Min_DL then
               Has_DL := True;
               Min_DL := DL;
            end if;
         end if;
         F := Ada_Pir_Load_I64 (F + ATC_OFF_PREV);
      end loop;
   end Check_Abort_Or_Atc;

   procedure Defer_Abort_Push is
      D : constant Long_Integer := Ada_Pir_Tls_Get (TLS_ABORT_DEFER);
   begin
      Ada_Pir_Tls_Set (TLS_ABORT_DEFER, D + 1);
   end Defer_Abort_Push;

   -- Decrement abort deferral depth; returns True iff depth transitioned 1 -> 0 (RM 9.8(16, 19)).
   function Defer_Abort_Pop_Check return Boolean is
      D : constant Long_Integer := Ada_Pir_Tls_Get (TLS_ABORT_DEFER);
   begin
      if D > 0 then
         Ada_Pir_Tls_Set (TLS_ABORT_DEFER, D - 1);
         return D = 1;
      end if;
      return False;
   end Defer_Abort_Pop_Check;

   procedure Defer_Abort_Pop is
      Unused : Boolean;
      pragma Unreferenced (Unused);
   begin
      Unused := Defer_Abort_Pop_Check;
   end Defer_Abort_Pop;

   -- Exported abort deferral entry points for RM 9.8(5)-(11) controlled operations
   procedure Abort_Defer;
   pragma Export (C, Abort_Defer, "__ada_abort_defer");

   procedure Abort_Undefer;
   pragma Export (C, Abort_Undefer, "__ada_abort_undefer");

   procedure Abort_Defer is
   begin
      Defer_Abort_Push;
   end Abort_Defer;

   procedure Abort_Undefer is
   begin
      if Defer_Abort_Pop_Check then
         Atc_Check;
      end if;
   end Abort_Undefer;

   -- Immediately notify an ATC frame attached to a completing Call_Node (eliminates
   -- the race where a proxied protected entry completes before Atc_Entry_Worker wakes up).
   procedure Notify_Node_Atc (Node : Long_Integer; Exc_Kind : Integer) is
      Atc : Long_Integer;
   begin
      if Node = 0 then
         return;
      end if;
      Atc := Ada_Pir_Load_I64 (Node + CN_OFF_ATC);
      if Atc /= 0 then
         if Exc_Kind = 1 then
            Ada_Pir_Memcpy (Atc + ATC_OFF_EXC, Node + CN_OFF_EXC, EXC_OCC_SIZE);
         end if;
         Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, Exc_Kind);
         Atomic_Store_I32 (Atc + ATC_OFF_TRIGGERED, 1);
      end if;
   end Notify_Node_Atc;

   function Alloc_Call_Node (Params : Long_Integer) return Long_Integer is
      Node : constant Long_Integer := Alloc_Addr (CN_SIZE);
   begin
      Ada_Pir_Store_I64 (Node + CN_OFF_NEXT, 0);
      Ada_Pir_Store_I64 (Node + CN_OFF_PARAMS, Params);
      Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_QUEUED);
      Ada_Pir_Store_I32 (Node + CN_OFF_REQ_KIND, 0);
      Ada_Pir_Store_I64 (Node + CN_OFF_REQ_TARGET, 0);
      Ada_Pir_Store_I32 (Node + CN_OFF_REQ_IDX, 0);
      Ada_Pir_Store_I32 (Node + CN_OFF_REQ_ABORT, 0);
      Ada_Pir_Store_I64 (Node + CN_OFF_ATC, 0);
      Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 1);
      Ada_Pir_Store_I32 (Node + CN_OFF_CALL_MODE, 0);
      Ada_Pir_Store_I64 (Node + CN_OFF_DEADLINE, 0);
      Ada_Pir_Store_I32 (Node + CN_OFF_REQ_ACK, 0);
      Ada_Pir_Store_I64 (Node + CN_OFF_REQ_NODE, 0);
      return Node;
   end Alloc_Call_Node;

   -- Forward declaration for unified cross-kind entry call + requeue dispatcher
   function Do_Call_Loop_Ex
     (Init_Kind      : Integer;
      Init_Target    : Long_Integer;
      Init_Idx       : Integer;
      Params         : Long_Integer;
      Init_Mode      : Integer;
      Init_Deadline  : Long_Integer;
      Init_Abortable : Boolean) return Integer;

   -- =========================================================================
   -- Unified Entry Queue Helpers (shared by tasks & protected objects, O(1) enqueue)
   -- =========================================================================

   procedure Entry_Queue_Enqueue
     (Qs       : Long_Integer;
      Alloc_NE : Integer;
      EIdx     : Integer;
      Node     : Long_Integer)
   is
      Q    : Long_Integer;
      Tail : Long_Integer;
      Cnt  : Integer;
   begin
      if EIdx < 0 or else EIdx >= Alloc_NE then
         return;
      end if;
      Q := Qs + Long_Integer (EIdx) * EQ_SIZE;
      Ada_Pir_Store_I64 (Node + CN_OFF_NEXT, 0);
      Ada_Pir_Store_I32 (Node + CN_OFF_REQ_IDX, EIdx);
      Tail := Ada_Pir_Load_I64 (Q + EQ_OFF_TAIL);
      if Tail = 0 then
         Ada_Pir_Store_I64 (Q + EQ_OFF_HEAD, Node);
         Ada_Pir_Store_I64 (Q + EQ_OFF_TAIL, Node);
      else
         Ada_Pir_Store_I64 (Tail + CN_OFF_NEXT, Node);
         Ada_Pir_Store_I64 (Q + EQ_OFF_TAIL, Node);
      end if;
      Cnt := Ada_Pir_Load_I32 (Q + EQ_OFF_COUNT);
      Ada_Pir_Store_I32 (Q + EQ_OFF_COUNT, Cnt + 1);
   end Entry_Queue_Enqueue;

   function Entry_Queue_Dequeue
     (Qs       : Long_Integer;
      Alloc_NE : Integer;
      EIdx     : Integer) return Long_Integer
   is
      Q    : Long_Integer;
      Head : Long_Integer;
      Nxt  : Long_Integer;
      Cnt  : Integer;
   begin
      if EIdx < 0 or else EIdx >= Alloc_NE then
         return 0;
      end if;
      Q    := Qs + Long_Integer (EIdx) * EQ_SIZE;
      Head := Ada_Pir_Load_I64 (Q + EQ_OFF_HEAD);
      if Head = 0 then
         return 0;
      end if;
      Nxt := Ada_Pir_Load_I64 (Head + CN_OFF_NEXT);
      Ada_Pir_Store_I64 (Q + EQ_OFF_HEAD, Nxt);
      if Nxt = 0 then
         Ada_Pir_Store_I64 (Q + EQ_OFF_TAIL, 0);
      end if;
      Ada_Pir_Store_I64 (Head + CN_OFF_NEXT, 0);
      Cnt := Ada_Pir_Load_I32 (Q + EQ_OFF_COUNT);
      if Cnt > 0 then
         Ada_Pir_Store_I32 (Q + EQ_OFF_COUNT, Cnt - 1);
      end if;
      return Head;
   end Entry_Queue_Dequeue;

   function Entry_Queue_Remove
     (Qs       : Long_Integer;
      Alloc_NE : Integer;
      EIdx     : Integer;
      Node     : Long_Integer) return Boolean
   is
      Q    : Long_Integer;
      Prev : Long_Integer := 0;
      Cur  : Long_Integer;
      Nxt  : Long_Integer;
      Cnt  : Integer;
   begin
      if EIdx < 0 or else EIdx >= Alloc_NE then
         return False;
      end if;
      Q   := Qs + Long_Integer (EIdx) * EQ_SIZE;
      Cur := Ada_Pir_Load_I64 (Q + EQ_OFF_HEAD);
      while Cur /= 0 loop
         if Cur = Node then
            Nxt := Ada_Pir_Load_I64 (Cur + CN_OFF_NEXT);
            if Prev = 0 then
               Ada_Pir_Store_I64 (Q + EQ_OFF_HEAD, Nxt);
            else
               Ada_Pir_Store_I64 (Prev + CN_OFF_NEXT, Nxt);
            end if;
            if Ada_Pir_Load_I64 (Q + EQ_OFF_TAIL) = Cur then
               Ada_Pir_Store_I64 (Q + EQ_OFF_TAIL, Prev);
            end if;
            Ada_Pir_Store_I64 (Cur + CN_OFF_NEXT, 0);
            Cnt := Ada_Pir_Load_I32 (Q + EQ_OFF_COUNT);
            if Cnt > 0 then
               Ada_Pir_Store_I32 (Q + EQ_OFF_COUNT, Cnt - 1);
            end if;
            return True;
         end if;
         Prev := Cur;
         Cur  := Ada_Pir_Load_I64 (Cur + CN_OFF_NEXT);
      end loop;
      return False;
   end Entry_Queue_Remove;

   function Entry_Queue_Count
     (Qs       : Long_Integer;
      Alloc_NE : Integer;
      EIdx     : Integer) return Integer
   is
   begin
      if EIdx < 0 or else EIdx >= Alloc_NE then
         return 0;
      end if;
      return Ada_Pir_Load_I32 (Qs + Long_Integer (EIdx) * EQ_SIZE + EQ_OFF_COUNT);
   end Entry_Queue_Count;

   procedure Task_Queue_Enqueue (T : Long_Integer; EIdx : Integer; Node : Long_Integer) is
   begin
      Entry_Queue_Enqueue (Ada_Pir_Load_I64 (T + TCB_OFF_QUEUES), Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE), EIdx, Node);
   end Task_Queue_Enqueue;

   function Task_Queue_Dequeue (T : Long_Integer; EIdx : Integer) return Long_Integer is
   begin
      return Entry_Queue_Dequeue (Ada_Pir_Load_I64 (T + TCB_OFF_QUEUES), Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE), EIdx);
   end Task_Queue_Dequeue;

   function Task_Queue_Remove (T : Long_Integer; EIdx : Integer; Node : Long_Integer) return Boolean is
   begin
      return Entry_Queue_Remove
        (Ada_Pir_Load_I64 (T + TCB_OFF_QUEUES), Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE), EIdx, Node);
   end Task_Queue_Remove;

   function Task_Queue_Count_Locked (T : Long_Integer; EIdx : Integer) return Integer is
   begin
      return Entry_Queue_Count (Ada_Pir_Load_I64 (T + TCB_OFF_QUEUES), Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE), EIdx);
   end Task_Queue_Count_Locked;

   procedure Prot_Queue_Enqueue (Hdr : Long_Integer; EIdx : Integer; Node : Long_Integer) is
   begin
      Entry_Queue_Enqueue
        (Ada_Pir_Load_I64 (Hdr + PROT_OFF_QUEUES), Ada_Pir_Load_I32 (Hdr + PROT_OFF_ALLOC_NE), EIdx, Node);
   end Prot_Queue_Enqueue;

   function Prot_Queue_Dequeue (Hdr : Long_Integer; EIdx : Integer) return Long_Integer is
   begin
      return Entry_Queue_Dequeue
        (Ada_Pir_Load_I64 (Hdr + PROT_OFF_QUEUES), Ada_Pir_Load_I32 (Hdr + PROT_OFF_ALLOC_NE), EIdx);
   end Prot_Queue_Dequeue;

   function Prot_Queue_Remove (Hdr : Long_Integer; EIdx : Integer; Node : Long_Integer) return Boolean is
   begin
      return Entry_Queue_Remove
        (Ada_Pir_Load_I64 (Hdr + PROT_OFF_QUEUES), Ada_Pir_Load_I32 (Hdr + PROT_OFF_ALLOC_NE), EIdx, Node);
   end Prot_Queue_Remove;

   function Prot_Queue_Count_Locked (Hdr : Long_Integer; EIdx : Integer) return Integer is
   begin
      return Entry_Queue_Count
        (Ada_Pir_Load_I64 (Hdr + PROT_OFF_QUEUES), Ada_Pir_Load_I32 (Hdr + PROT_OFF_ALLOC_NE), EIdx);
   end Prot_Queue_Count_Locked;

   procedure Set_Open_Entry (T : Long_Integer; EIdx : Integer) is
      Alloc_NE : constant Integer := Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE);
      Open_Arr : constant Long_Integer := Ada_Pir_Load_I64 (T + TCB_OFF_OPEN_ARR);
   begin
      if EIdx >= 0 and then EIdx < Alloc_NE then
         Ada_Pir_Store_U8 (Open_Arr + Long_Integer (EIdx), 1);
      end if;
   end Set_Open_Entry;

   procedure Clear_Open_Entries (T : Long_Integer) is
      Alloc_NE : constant Integer := Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE);
      Open_Arr : constant Long_Integer := Ada_Pir_Load_I64 (T + TCB_OFF_OPEN_ARR);
   begin
      Ada_Pir_Memset (Open_Arr, 0, Long_Integer (Alloc_NE));
   end Clear_Open_Entries;

   function Is_Entry_Open (T : Long_Integer; EIdx : Integer) return Boolean is
      Alloc_NE : constant Integer := Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE);
      Open_Arr : constant Long_Integer := Ada_Pir_Load_I64 (T + TCB_OFF_OPEN_ARR);
   begin
      if EIdx < 0 or else EIdx >= Alloc_NE then
         return False;
      end if;
      return Ada_Pir_Load_U8 (Open_Arr + Long_Integer (EIdx)) /= 0;
   end Is_Entry_Open;

   -- Record cur_call tracking on Self (or main thread's Wake_Rec when ATC is active).
   -- Returns False iff Check_Abnormal is True and caller is already abnormal / abortable.
   function Set_Self_Cur_Call
     (Self           : Long_Integer;
      Kind           : Integer;
      Idx            : Integer;
      Tgt            : Long_Integer;
      Node           : Long_Integer;
      Abortable      : Boolean;
      Check_Abnormal : Boolean) return Boolean
   is
      SMtx : Long_Integer;
      W    : Long_Integer;
   begin
      if Self /= 0 then
         SMtx := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
         Pir_Os_Mutex_Lock (SMtx);
         if Check_Abnormal
           and then Abortable
           and then Ada_Pir_Tls_Get (TLS_ABORT_DEFER) = 0
           and then Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0
         then
            Pir_Os_Mutex_Unlock (SMtx);
            return False;
         end if;
         Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_KIND, Kind);
         Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_IDX, Idx);
         Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_TGT, Tgt);
         Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_NODE, Node);
         if Abortable then
            Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_ABT, 1);
         else
            Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_ABT, 0);
         end if;
         Pir_Os_Mutex_Unlock (SMtx);
      elsif Ada_Pir_Tls_Get (TLS_ATC_TOP) /= 0 then
         W := Get_Thread_Wake_Rec;
         SMtx := Ada_Pir_Load_I64 (W);
         Pir_Os_Mutex_Lock (SMtx);
         Ada_Pir_Store_I64 (W + MW_OFF_TGT, Tgt);
         Pir_Os_Mutex_Unlock (SMtx);
      end if;
      return True;
   end Set_Self_Cur_Call;

   -- Clear cur_call tracking on Self (caller must NOT hold Target.Mtx or Prot.Mtx).
   -- Also drains any in-flight Atc_Entry_Worker CV broadcast on the prior target.
   procedure Clear_Self_Cur_Call (Self : Long_Integer) is
      SMtx : Long_Integer;
      SCv  : Long_Integer;
      W    : Long_Integer;
   begin
      if Self /= 0 then
         SMtx := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
         SCv  := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
         Pir_Os_Mutex_Lock (SMtx);
         Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_KIND, 0);
         Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_IDX, 0);
         Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_TGT, 0);
         Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_NODE, 0);
         Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_ABT, 0);
         while Ada_Pir_Load_I32 (Self + TCB_OFF_SIG_BUSY) > 0 loop
            Pir_Os_Cond_Wait (SCv, SMtx);
         end loop;
         Pir_Os_Mutex_Unlock (SMtx);
      else
         W := Ada_Pir_Tls_Get (TLS_MAIN_WAKE);
         if W /= 0 then
            SMtx := Ada_Pir_Load_I64 (W);
            SCv  := Ada_Pir_Load_I64 (W + 8);
            Pir_Os_Mutex_Lock (SMtx);
            Ada_Pir_Store_I64 (W + MW_OFF_TGT, 0);
            while Ada_Pir_Load_I32 (W + MW_OFF_SIG_BUSY) > 0 loop
               Pir_Os_Cond_Wait (SCv, SMtx);
            end loop;
            Pir_Os_Mutex_Unlock (SMtx);
         end if;
      end if;
   end Clear_Self_Cur_Call;

   -- =========================================================================
   -- Protected Objects (RM 9.4 - 9.5)
   -- =========================================================================

   function Prot_Create
     (Obj_Ptr     : Long_Integer;
      Num_Entries : Integer;
      Barrier_Tbl : Long_Integer;
      Body_Tbl    : Long_Integer) return Long_Integer
   is
      H  : constant Long_Integer := Alloc_Addr (PROT_SIZE);
      NE : Integer := Num_Entries;
      Qs : Long_Integer;
   begin
      if NE <= 0 then
         NE := 1;
      end if;
      Qs := Pir_Os_Calloc (Long_Integer (NE), EQ_SIZE);
      Ada_Pir_Store_I64 (H + PROT_OFF_MTX,       Pir_Os_Mutex_New (1));
      Ada_Pir_Store_I64 (H + PROT_OFF_CV,        Pir_Os_Cond_New);
      Ada_Pir_Store_I64 (H + PROT_OFF_OBJ,       Obj_Ptr);
      Ada_Pir_Store_I32 (H + PROT_OFF_NE,        Num_Entries);
      Ada_Pir_Store_I32 (H + PROT_OFF_ALLOC_NE,  NE);
      Ada_Pir_Store_I64 (H + PROT_OFF_BTBL,      Barrier_Tbl);
      Ada_Pir_Store_I64 (H + PROT_OFF_BODYT,     Body_Tbl);
      Ada_Pir_Store_I64 (H + PROT_OFF_QUEUES,    Qs);
      Ada_Pir_Store_I32 (H + PROT_OFF_WAITERS,   0);
      Ada_Pir_Store_I32 (H + PROT_OFF_FINALIZED, 0);
      return H;
   end Prot_Create;

   procedure Prot_Release_Waiter_Locked (Hdr : Long_Integer) is
      Rem_W : constant Integer := Ada_Pir_Load_I32 (Hdr + PROT_OFF_WAITERS) - 1;
   begin
      Ada_Pir_Store_I32 (Hdr + PROT_OFF_WAITERS, Rem_W);
      if Rem_W = 0 and then Ada_Pir_Load_I32 (Hdr + PROT_OFF_FINALIZED) /= 0 then
         Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (Hdr + PROT_OFF_CV));
      end if;
   end Prot_Release_Waiter_Locked;

   -- Cancel every queued caller across all entries with Program_Error (RM 9.4(20), 9.5.3(7)).
   -- Caller MUST hold Hdr.Mtx.
   procedure Fail_All_Prot_Queues_Locked (Hdr : Long_Integer) is
      NE   : constant Integer := Ada_Pir_Load_I32 (Hdr + PROT_OFF_NE);
      Cv   : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_CV);
      Node : Long_Integer;
   begin
      for I in 0 .. NE - 1 loop
         loop
            Node := Prot_Queue_Dequeue (Hdr, I);
            exit when Node = 0;
            Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_PROT_PROG_ERR);
            Notify_Node_Atc (Node, 3);
         end loop;
      end loop;
      Pir_Os_Cond_Broadcast (Cv);
   end Fail_All_Prot_Queues_Locked;

   -- Finalizer callback registered by Emit_Init_Protected on the scope Fin_List (RM 9.4(20))
   procedure Prot_Fin_Obj (Obj_Ptr : Long_Integer);
   pragma Export (C, Prot_Fin_Obj, "__ada_prot_fin_obj");

   procedure Prot_Fin_Obj (Obj_Ptr : Long_Integer) is
      Hdr : Long_Integer;
      Mtx : Long_Integer;
      Cv  : Long_Integer;
   begin
      if Obj_Ptr = 0 then
         return;
      end if;
      Hdr := Ada_Pir_Load_I64 (Obj_Ptr);
      if Hdr = 0 then
         return;
      end if;
      Ada_Pir_Store_I64 (Obj_Ptr, 0);
      Mtx := Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Hdr + PROT_OFF_CV);
      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Store_I32 (Hdr + PROT_OFF_FINALIZED, 1);
      Fail_All_Prot_Queues_Locked (Hdr);
      while Ada_Pir_Load_I32 (Hdr + PROT_OFF_WAITERS) > 0 loop
         Pir_Os_Cond_Wait (Cv, Mtx);
      end loop;
      Pir_Os_Mutex_Unlock (Mtx);
      Pir_Os_Cond_Free (Cv);
      Pir_Os_Mutex_Free (Mtx);
      Free_Addr (Ada_Pir_Load_I64 (Hdr + PROT_OFF_QUEUES));
      Free_Addr (Hdr);
   end Prot_Fin_Obj;

   procedure Prot_Lock (Hdr : Long_Integer) is
   begin
      if Hdr /= 0 then
         Pir_Os_Mutex_Lock (Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX));
         Defer_Abort_Push;
      end if;
   end Prot_Lock;

   procedure Prot_Unlock (Hdr : Long_Integer) is
      Check_Abt : Boolean;
   begin
      if Hdr /= 0 then
         Check_Abt := Defer_Abort_Pop_Check;
         Pir_Os_Mutex_Unlock (Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX));
         if Check_Abt then
            Atc_Check;
         end if;
      end if;
   end Prot_Unlock;

   -- Evaluate barrier while abort-deferred: returns 0=false, 1=true, 2=exception raised
   function Eval_Prot_Barrier_Locked
     (BFn  : Long_Integer;
      Obj  : Long_Integer;
      EIdx : Integer) return Integer
   is
      Res : Integer;
   begin
      if BFn = 0 then
         return 1;
      end if;
      Defer_Abort_Push;
      Res := Ada_Pir_Call_Prot_Barrier_Idx (BFn, Obj, EIdx);
      Defer_Abort_Pop;
      return Res;
   end Eval_Prot_Barrier_Locked;

   -- Synchronously pre-enqueue a Call_Node onto a target task's entry queue while still
   -- inside a protected action (strict Prot.Mtx -> Task.Mtx lock order; preserves exact
   -- FIFO requeue order across consecutive proxy executions — RM 9.5.4(7)).
   function Pre_Enqueue_Task_Requeue
     (T_Tgt     : Long_Integer;
      T_Idx     : Integer;
      Params    : Long_Integer;
      T_Abt     : Integer;
      Call_Mode : Integer;
      Deadline  : Long_Integer) return Long_Integer
   is
      TMtx : constant Long_Integer := Ada_Pir_Load_I64 (T_Tgt + TCB_OFF_MTX);
      TCv  : constant Long_Integer := Ada_Pir_Load_I64 (T_Tgt + TCB_OFF_CV);
      TN   : constant Long_Integer := Alloc_Call_Node (Params);
      Eff_M : Integer := Call_Mode;
   begin
      Ada_Pir_Store_I32 (TN + CN_OFF_ABORTABLE, T_Abt);
      if T_Abt = 0 then
         Eff_M := 0;
      end if;
      Ada_Pir_Store_I32 (TN + CN_OFF_CALL_MODE, Eff_M);
      Ada_Pir_Store_I64 (TN + CN_OFF_DEADLINE, Deadline);

      Pir_Os_Mutex_Lock (TMtx);
      if Ada_Pir_Load_I32 (T_Tgt + TCB_OFF_STATE) >= 2
        or else Atomic_Load_I32 (T_Tgt + TCB_OFF_ABNORMAL) /= 0
        or else Atomic_Load_I32 (T_Tgt + TCB_OFF_BODY_DONE) /= 0
      then
         Ada_Pir_Store_I32 (TN + CN_OFF_DONE, CALL_ABORTED);
      elsif Eff_M = 1
        and then (not Is_Entry_Open (T_Tgt, T_Idx)
                  or else Task_Queue_Count_Locked (T_Tgt, T_Idx) > 0)
      then
         Ada_Pir_Store_I32 (TN + CN_OFF_DONE, CALL_CANCELLED_COND);
      else
         if Eff_M = 1 then
            Clear_Open_Entries (T_Tgt);
         end if;
         Task_Queue_Enqueue (T_Tgt, T_Idx, TN);
         Pir_Os_Cond_Broadcast (TCv);
      end if;
      Pir_Os_Mutex_Unlock (TMtx);
      return TN;
   end Pre_Enqueue_Task_Requeue;

   -- Service all open non-empty entry queues while mutex is held (proxy execution).
   -- Returns True iff evaluating a barrier propagated an exception (in which case
   -- all queued callers across all entries have already been woken with Program_Error).
   function Service_Prot_Queues (Hdr : Long_Integer) return Boolean is
      NE    : constant Integer := Ada_Pir_Load_I32 (Hdr + PROT_OFF_NE);
      Obj   : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_OBJ);
      BTbl  : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_BTBL);
      BodyT : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_BODYT);
      Cv    : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_CV);
      Again : Boolean := True;
      BFn   : Long_Integer;
      EFn   : Long_Integer;
      Node  : Long_Integer;
      BR    : Integer;
      Rc    : Integer;
   begin
      while Again loop
         Again := False;
         for I in 0 .. NE - 1 loop
            if Prot_Queue_Count_Locked (Hdr, I) > 0 then
               BFn := Ada_Pir_Load_I64 (BTbl + Long_Integer (I) * 8);
               BR  := Eval_Prot_Barrier_Locked (BFn, Obj, I);
               if BR = 2 then
                  Fail_All_Prot_Queues_Locked (Hdr);
                  return True;
               elsif BR /= 0 then
                  Node := Prot_Queue_Dequeue (Hdr, I);
                  if Node /= 0 then
                     Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ACCEPTED);
                     Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                     EFn := Ada_Pir_Load_I64 (BodyT + Long_Integer (I) * 8);
                     Rc := 0;
                     if EFn /= 0 then
                        Defer_Abort_Push;
                        Rc := Ada_Pir_Call_Prot_Entry_Idx
                          (EFn, Obj, Ada_Pir_Load_I64 (Node + CN_OFF_PARAMS), I, Node + CN_OFF_EXC);
                        Defer_Abort_Pop;
                     end if;
                     if Rc /= 0 then
                        -- Exception occurrence was copied directly into Node + CN_OFF_EXC
                        Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                        Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_DONE_EXC);
                        Notify_Node_Atc (Node, 1);
                        Pir_Os_Cond_Broadcast (Cv);
                     elsif Ada_Pir_Tls_Get (TLS_REQ_ACTIVE) /= 0 then
                        declare
                           T_Kind : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_KIND));
                           T_Tgt  : constant Long_Integer := Ada_Pir_Tls_Get (TLS_REQ_TARGET);
                           T_Idx  : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_IDX));
                           T_Abt  : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_ABORT));
                        begin
                           Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                           if T_Kind = 1 and then T_Tgt = Hdr then
                              if T_Abt /= 0 and then Ada_Pir_Load_I32 (Node + CN_OFF_CALL_MODE) = 1 then
                                 declare
                                    TBFn : constant Long_Integer := Ada_Pir_Load_I64 (BTbl + Long_Integer (T_Idx) * 8);
                                    TBR  : Integer := 0;
                                 begin
                                    if Prot_Queue_Count_Locked (Hdr, T_Idx) = 0 then
                                       TBR := Eval_Prot_Barrier_Locked (TBFn, Obj, T_Idx);
                                       if TBR = 2 then
                                          Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_PROT_PROG_ERR);
                                          Notify_Node_Atc (Node, 3);
                                          Fail_All_Prot_Queues_Locked (Hdr);
                                          return True;
                                       end if;
                                    end if;
                                    if TBR = 0 then
                                       Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_CANCELLED_COND);
                                       Pir_Os_Cond_Broadcast (Cv);
                                    else
                                       Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, T_Abt);
                                       Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_QUEUED);
                                       Prot_Queue_Enqueue (Hdr, T_Idx, Node);
                                    end if;
                                 end;
                              else
                                 Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, T_Abt);
                                 if T_Abt = 0 then
                                    Ada_Pir_Store_I32 (Node + CN_OFF_CALL_MODE, 0);
                                 end if;
                                 Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_QUEUED);
                                 Prot_Queue_Enqueue (Hdr, T_Idx, Node);
                              end if;
                           else
                              Ada_Pir_Store_I32 (Node + CN_OFF_REQ_KIND, T_Kind);
                              Ada_Pir_Store_I64 (Node + CN_OFF_REQ_TARGET, T_Tgt);
                              Ada_Pir_Store_I32 (Node + CN_OFF_REQ_IDX, T_Idx);
                              Ada_Pir_Store_I32 (Node + CN_OFF_REQ_ABORT, T_Abt);
                              if T_Kind = 0 and then T_Tgt /= 0
                                and then Ada_Pir_Load_I64 (Node + CN_OFF_ATC) = 0
                              then
                                 Ada_Pir_Store_I64
                                   (Node + CN_OFF_REQ_NODE,
                                    Pre_Enqueue_Task_Requeue
                                      (T_Tgt, T_Idx,
                                       Ada_Pir_Load_I64 (Node + CN_OFF_PARAMS),
                                       T_Abt,
                                       Ada_Pir_Load_I32 (Node + CN_OFF_CALL_MODE),
                                       Ada_Pir_Load_I64 (Node + CN_OFF_DEADLINE)));
                              else
                                 Ada_Pir_Store_I64 (Node + CN_OFF_REQ_NODE, 0);
                              end if;
                              Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_REQUEUED);
                              Pir_Os_Cond_Broadcast (Cv);
                           end if;
                        end;
                     else
                        Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_DONE_OK);
                        Notify_Node_Atc (Node, 0);
                        Pir_Os_Cond_Broadcast (Cv);
                     end if;
                     Again := True;
                     exit;
                  end if;
               end if;
            end if;
         end loop;
      end loop;
      return False;
   end Service_Prot_Queues;

   procedure Prot_Unlock_And_Service (Hdr : Long_Integer) is
      type Occ_Words is array (0 .. 33) of Long_Integer;
      Saved_Occ : Occ_Words;
      Occ_Addr  : Long_Integer;
      Bar_Exc   : Boolean;
      Check_Abt : Boolean;
      pragma Unreferenced (Bar_Exc);
   begin
      if Hdr /= 0 then
         -- Preserve active TLS Exception_Occurrence across queued proxy entry calls
         -- in case Prot_Unlock_And_Service is running during exception unwinding.
         Occ_Addr := Ada_Pir_Tls_Occ_Addr;
         for K in 0 .. 33 loop
            Saved_Occ (K) := Ada_Pir_Load_I64 (Occ_Addr + Long_Integer (K) * 8);
         end loop;
         Bar_Exc := Service_Prot_Queues (Hdr);
         for K in 0 .. 33 loop
            Ada_Pir_Store_I64 (Occ_Addr + Long_Integer (K) * 8, Saved_Occ (K));
         end loop;
         Check_Abt := Defer_Abort_Pop_Check;
         Pir_Os_Mutex_Unlock (Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX));
         if Check_Abt then
            Atc_Check;
         end if;
      end if;
   end Prot_Unlock_And_Service;

   procedure Prot_Entry_Call (Hdr : Long_Integer; Entry_Idx : Integer; Pkt : Long_Integer) is
      Unused : Integer;
      pragma Unreferenced (Unused);
   begin
      Unused := Do_Call_Loop_Ex (1, Hdr, Entry_Idx, Pkt, 0, 0, True);
   end Prot_Entry_Call;

   function Prot_Entry_Call_Cond (Hdr : Long_Integer; Entry_Idx : Integer; Pkt : Long_Integer) return Integer is
   begin
      return Do_Call_Loop_Ex (1, Hdr, Entry_Idx, Pkt, 1, 0, True);
   end Prot_Entry_Call_Cond;

   function Prot_Entry_Call_Timed
     (Hdr       : Long_Integer;
      Entry_Idx : Integer;
      Pkt       : Long_Integer;
      Delay_Ns  : Long_Integer) return Integer is
   begin
      if Delay_Ns <= 0 then
         return Do_Call_Loop_Ex (1, Hdr, Entry_Idx, Pkt, 1, 0, True);
      end if;
      return Do_Call_Loop_Ex (1, Hdr, Entry_Idx, Pkt, 2, Pir_Os_Clock_Mono_Ns + Delay_Ns, True);
   end Prot_Entry_Call_Timed;

   function Prot_Entry_Count (Hdr : Long_Integer; Entry_Idx : Integer) return Integer is
      NE : Integer;
   begin
      if Hdr = 0 then
         return 0;
      end if;
      NE := Ada_Pir_Load_I32 (Hdr + PROT_OFF_NE);
      if Entry_Idx < 0 or else Entry_Idx >= NE then
         return 0;
      end if;
      return Prot_Queue_Count_Locked (Hdr, Entry_Idx);
   end Prot_Entry_Count;

   procedure Prot_Requeue_Ex
     (Target_Kind   : Integer;
      Target_Handle : Long_Integer;
      Target_Idx    : Integer;
      With_Abort    : Integer) is
   begin
      Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 1);
      Ada_Pir_Tls_Set (TLS_REQ_KIND, Long_Integer (Target_Kind));
      Ada_Pir_Tls_Set (TLS_REQ_TARGET, Target_Handle);
      Ada_Pir_Tls_Set (TLS_REQ_IDX, Long_Integer (Target_Idx));
      Ada_Pir_Tls_Set (TLS_REQ_ABORT, Long_Integer (With_Abort));
   end Prot_Requeue_Ex;

   procedure Prot_Requeue (Target_Hdr : Long_Integer; Target_Idx : Integer; With_Abort : Integer) is
   begin
      Prot_Requeue_Ex (1, Target_Hdr, Target_Idx, With_Abort);
   end Prot_Requeue;

   -- =========================================================================
   -- Unified Entry Call + Requeue Dispatcher (Task <-> Protected, Uncond/Cond/Timed)
   -- =========================================================================

   -- Shared post-wait Call_Node terminal status dispatch (caller holds Mtx).
   function Finish_Call_Node
     (Self : Long_Integer;
      Mtx  : Long_Integer;
      Node : Long_Integer;
      St   : Integer) return Integer
   is
      Scratch : Long_Integer;
   begin
      if St = CALL_DONE_EXC then
         Scratch := Get_Tls_Exc_Scratch;
         Ada_Pir_Memcpy (Scratch, Node + CN_OFF_EXC, EXC_OCC_SIZE);
         Pir_Os_Mutex_Unlock (Mtx);
         Clear_Self_Cur_Call (Self);
         Free_Addr (Node);
         Ada_Pir_Raise_Occ (Scratch);
      end if;
      Pir_Os_Mutex_Unlock (Mtx);
      Clear_Self_Cur_Call (Self);
      Free_Addr (Node);
      if St = CALL_ABORTED then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      elsif St = CALL_PROT_PROG_ERR then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      elsif St = CALL_CANCELLED_ABORT then
         Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
      elsif St = CALL_CANCELLED_COND then
         Atc_Check;
         return 0;
      end if;
      Atc_Check;
      return 1;
   end Finish_Call_Node;

   -- Shared one-step abort/ATC/timeout wait for a queued Call_Node (caller holds Mtx).
   -- Returns True iff Node was cancelled (CN_OFF_DONE updated) and caller should exit loop.
   function Wait_With_Atc_Deadline
     (Self    : Long_Integer;
      Is_Prot : Boolean;
      Tgt     : Long_Integer;
      Mtx     : Long_Integer;
      Cv      : Long_Integer;
      Node    : Long_Integer) return Boolean
   is
      Now        : Long_Integer;
      Rem_Ns     : Long_Integer;
      Rc         : Integer;
      Hit        : Boolean;
      Atc_Has_DL : Boolean := False;
      Atc_Min_DL : Long_Integer := 0;
      Use_Timed  : Boolean := False;
      Wait_DL    : Long_Integer := 0;
      Removed    : Boolean;

      function Remove_From_Queue return Boolean is
         EIdx : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
      begin
         if Is_Prot then
            return Prot_Queue_Remove (Tgt, EIdx, Node);
         end if;
         return Task_Queue_Remove (Tgt, EIdx, Node);
      end Remove_From_Queue;
   begin
      -- Check abort / ATC while queued and abortable (RM 9.7.4 / 9.8)
      if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED
        and then Ada_Pir_Load_I32 (Node + CN_OFF_ABORTABLE) /= 0
      then
         Now := Pir_Os_Clock_Mono_Ns;
         Check_Abort_Or_Atc (Self, Now, Hit, Atc_Has_DL, Atc_Min_DL);
         if Hit then
            if Remove_From_Queue then
               Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_CANCELLED_ABORT);
               return True;
            end if;
         end if;
      end if;

      if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED then
         if Ada_Pir_Load_I32 (Node + CN_OFF_CALL_MODE) = 2 then
            Use_Timed := True;
            Wait_DL   := Ada_Pir_Load_I64 (Node + CN_OFF_DEADLINE);
         end if;
         if Atc_Has_DL and then (not Use_Timed or else Atc_Min_DL < Wait_DL) then
            Use_Timed := True;
            Wait_DL   := Atc_Min_DL;
         end if;
      end if;

      if Use_Timed then
         Now    := Pir_Os_Clock_Mono_Ns;
         Rem_Ns := Wait_DL - Now;
         if Rem_Ns <= 0 then
            if Ada_Pir_Load_I32 (Node + CN_OFF_CALL_MODE) = 2
              and then Now >= Ada_Pir_Load_I64 (Node + CN_OFF_DEADLINE)
            then
               Removed := Remove_From_Queue;
               if Removed then
                  Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_CANCELLED_COND);
                  return True;
               end if;
            end if;
         else
            Rc := Pir_Os_Cond_Timedwait_Ns (Cv, Mtx, Rem_Ns);
            if Rc = PIR_ERR_TIMEDOUT
              and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED
              and then Ada_Pir_Load_I32 (Node + CN_OFF_CALL_MODE) = 2
              and then Pir_Os_Clock_Mono_Ns >= Ada_Pir_Load_I64 (Node + CN_OFF_DEADLINE)
            then
               Removed := Remove_From_Queue;
               if Removed then
                  Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_CANCELLED_COND);
                  return True;
               end if;
            end if;
         end if;
      else
         Pir_Os_Cond_Wait (Cv, Mtx);
      end if;
      return False;
   end Wait_With_Atc_Deadline;

   function Do_Call_Loop_Ex
     (Init_Kind      : Integer;
      Init_Target    : Long_Integer;
      Init_Idx       : Integer;
      Params         : Long_Integer;
      Init_Mode      : Integer;
      Init_Deadline  : Long_Integer;
      Init_Abortable : Boolean) return Integer
   is
      Cur_Kind  : Integer := Init_Kind;
      Cur_Tgt   : Long_Integer := Init_Target;
      Cur_Idx   : Integer := Init_Idx;
      Cur_Mode  : Integer := Init_Mode;
      Cur_DL    : constant Long_Integer := Init_Deadline;
      Abortable : Boolean := Init_Abortable;
      Self      : constant Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      Ack_Mtx   : Long_Integer := 0;
      Ack_Cv    : Long_Integer := 0;
      Ack_Node  : Long_Integer := 0;
      Pre_Node  : Long_Integer := 0;

      procedure Send_Req_Ack is
      begin
         if Ack_Node /= 0 then
            Pir_Os_Mutex_Lock (Ack_Mtx);
            Ada_Pir_Store_I32 (Ack_Node + CN_OFF_REQ_ACK, 1);
            Pir_Os_Cond_Broadcast (Ack_Cv);
            Pir_Os_Mutex_Unlock (Ack_Mtx);
            Ack_Mtx  := 0;
            Ack_Cv   := 0;
            Ack_Node := 0;
         end if;
      end Send_Req_Ack;
   begin
      loop
         if Pre_Node = 0 and then Abortable and then Ada_Pir_Tls_Get (TLS_ABORT_DEFER) = 0 then
            declare
               Now0   : Long_Integer := 0;
               Hit0   : Boolean;
               HD0    : Boolean;
               MD0    : Long_Integer;
               pragma Unreferenced (HD0, MD0);
            begin
               if Ada_Pir_Tls_Get (TLS_ATC_TOP) /= 0 then
                  Now0 := Pir_Os_Clock_Mono_Ns;
               end if;
               Check_Abort_Or_Atc (Self, Now0, Hit0, HD0, MD0);
               if Hit0 then
                  Send_Req_Ack;
                  Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
               end if;
            end;
         end if;

         if Cur_Kind = 0 then
            -- Task entry call (unconditional, conditional, or timed)
            if Cur_Tgt = 0 then
               Send_Req_Ack;
               Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
            end if;
            declare
               Mtx     : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + TCB_OFF_MTX);
               Cv      : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + TCB_OFF_CV);
               Was_Pre : constant Boolean := (Pre_Node /= 0);
               Node    : Long_Integer;
               St      : Integer;
               Removed : Boolean;
               pragma Unreferenced (Removed);
            begin
               if Was_Pre then
                  Node     := Pre_Node;
                  Pre_Node := 0;
               else
                  Node := Alloc_Call_Node (Params);
                  if Abortable then
                     Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 1);
                  else
                     Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 0);
                  end if;
                  Ada_Pir_Store_I32 (Node + CN_OFF_CALL_MODE, Cur_Mode);
                  Ada_Pir_Store_I64 (Node + CN_OFF_DEADLINE, Cur_DL);
               end if;

               if not Set_Self_Cur_Call (Self, 1, Cur_Idx, Cur_Tgt, Node, Abortable, not Was_Pre) then
                  Free_Addr (Node);
                  Send_Req_Ack;
                  Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
               end if;

               Pir_Os_Mutex_Lock (Mtx);
               if not Was_Pre then
                  if Ada_Pir_Load_I32 (Cur_Tgt + TCB_OFF_STATE) >= 2
                    or else Atomic_Load_I32 (Cur_Tgt + TCB_OFF_ABNORMAL) /= 0
                    or else Atomic_Load_I32 (Cur_Tgt + TCB_OFF_BODY_DONE) /= 0
                  then
                     Pir_Os_Mutex_Unlock (Mtx);
                     Clear_Self_Cur_Call (Self);
                     Free_Addr (Node);
                     Send_Req_Ack;
                     Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
                  end if;

                  if Cur_Mode = 1 then
                     -- Conditional entry call: must be immediately open with empty queue
                     if not Is_Entry_Open (Cur_Tgt, Cur_Idx)
                       or else Task_Queue_Count_Locked (Cur_Tgt, Cur_Idx) > 0
                     then
                        Pir_Os_Mutex_Unlock (Mtx);
                        Clear_Self_Cur_Call (Self);
                        Free_Addr (Node);
                        Send_Req_Ack;
                        Atc_Check;
                        return 0;
                     end if;
                     Clear_Open_Entries (Cur_Tgt);
                  end if;

                  Task_Queue_Enqueue (Cur_Tgt, Cur_Idx, Node);
                  Pir_Os_Cond_Broadcast (Cv);
               end if;

               if Ack_Node /= 0 then
                  Pir_Os_Mutex_Unlock (Mtx);
                  Send_Req_Ack;
                  Pir_Os_Mutex_Lock (Mtx);
               end if;

               while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
                  if (Ada_Pir_Load_I32 (Cur_Tgt + TCB_OFF_STATE) >= 2
                      or else Atomic_Load_I32 (Cur_Tgt + TCB_OFF_BODY_DONE) /= 0)
                    and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED
                  then
                     if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED then
                        Removed := Task_Queue_Remove (Cur_Tgt, Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX), Node);
                     end if;
                     Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ABORTED);
                     exit;
                  end if;

                  exit when Wait_With_Atc_Deadline (Self, False, Cur_Tgt, Mtx, Cv, Node);
               end loop;

               St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
               if St = CALL_REQUEUED then
                  declare
                     Req_Abt : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_ABORT);
                  begin
                     Cur_Kind := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
                     Cur_Tgt  := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
                     Cur_Idx  := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
                     if Req_Abt /= 0 then
                        Abortable := True;
                     else
                        Abortable := False;
                        Cur_Mode  := 0;
                     end if;
                     -- Keep Node alive for Accept_End_Requeue synchronous handshake;
                     -- Accept_End_Requeue will free Node after Send_Req_Ack!
                     Ack_Mtx  := Mtx;
                     Ack_Cv   := Cv;
                     Ack_Node := Node;
                     Pir_Os_Mutex_Unlock (Mtx);
                     Clear_Self_Cur_Call (Self);
                  end;
               else
                  return Finish_Call_Node (Self, Mtx, Node, St);
               end if;
            end;
         else
            -- Protected entry call (unconditional, conditional, or timed)
            if Cur_Tgt = 0 then
               Send_Req_Ack;
               Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
            end if;
            declare
               Mtx          : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_MTX);
               Cv           : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_CV);
               Obj          : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_OBJ);
               BTbl         : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_BTBL);
               BodyT        : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_BODYT);
               BFn          : Long_Integer;
               EFn          : Long_Integer;
               Exc_B        : Long_Integer;
               Node         : Long_Integer;
               St           : Integer;
               BR           : Integer;
               Rc           : Integer;
               Bar_Exc      : Boolean;
               Do_Wait_Node : Boolean := False;
               Wait_Idx     : Integer := Cur_Idx;
            begin
               Pir_Os_Mutex_Lock (Mtx);
               if Ada_Pir_Load_I32 (Cur_Tgt + PROT_OFF_FINALIZED) /= 0 then
                  Pir_Os_Mutex_Unlock (Mtx);
                  Send_Req_Ack;
                  Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
               end if;

               BR := 0;
               if Prot_Queue_Count_Locked (Cur_Tgt, Cur_Idx) = 0 then
                  BFn := Ada_Pir_Load_I64 (BTbl + Long_Integer (Cur_Idx) * 8);
                  BR  := Eval_Prot_Barrier_Locked (BFn, Obj, Cur_Idx);
                  if BR = 2 then
                     Fail_All_Prot_Queues_Locked (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (Mtx);
                     Send_Req_Ack;
                     Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                  end if;
               end if;

               if BR /= 0 then
                  -- RM 9.5.4(9): Release accepting task as soon as requeued call enters target PO
                  -- (strict Prot.Mtx -> Ack_Mtx/Task.Mtx lock order).
                  Send_Req_Ack;
                  Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                  EFn := Ada_Pir_Load_I64 (BodyT + Long_Integer (Cur_Idx) * 8);
                  Rc := 0;
                  Exc_B := Alloc_Addr (EXC_OCC_SIZE);
                  if EFn /= 0 then
                     Defer_Abort_Push;
                     Rc := Ada_Pir_Call_Prot_Entry_Idx (EFn, Obj, Params, Cur_Idx, Exc_B);
                     Defer_Abort_Pop;
                  end if;
                  if Rc /= 0 then
                     Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                     Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (Mtx);
                     if Bar_Exc then
                        Free_Addr (Exc_B);
                        Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                     end if;
                     declare
                        Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
                     begin
                        Ada_Pir_Memcpy (Scratch, Exc_B, EXC_OCC_SIZE);
                        Free_Addr (Exc_B);
                        Ada_Pir_Raise_Occ (Scratch);
                     end;
                  end if;
                  Free_Addr (Exc_B);
                  if Ada_Pir_Tls_Get (TLS_REQ_ACTIVE) /= 0 then
                     declare
                        T_Kind : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_KIND));
                        T_Tgt  : constant Long_Integer := Ada_Pir_Tls_Get (TLS_REQ_TARGET);
                        T_Idx  : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_IDX));
                        T_Abt  : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_ABORT));
                     begin
                        Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                        if T_Abt /= 0 then
                           Abortable := True;
                        else
                           Abortable := False;
                           Cur_Mode  := 0;
                        end if;
                        if T_Kind = 1 and then T_Tgt = Cur_Tgt then
                           -- Internal requeue stays inside protected action
                           if Cur_Mode = 1 then
                              -- Conditional requeue with abort on same PO: check immediate openness
                              declare
                                 TBFn : constant Long_Integer := Ada_Pir_Load_I64 (BTbl + Long_Integer (T_Idx) * 8);
                                 TBR  : Integer := 0;
                              begin
                                 if Prot_Queue_Count_Locked (Cur_Tgt, T_Idx) = 0 then
                                    TBR := Eval_Prot_Barrier_Locked (TBFn, Obj, T_Idx);
                                    if TBR = 2 then
                                       Fail_All_Prot_Queues_Locked (Cur_Tgt);
                                       Pir_Os_Mutex_Unlock (Mtx);
                                       Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                                    end if;
                                 end if;
                                 if TBR = 0 then
                                    Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                                    Pir_Os_Mutex_Unlock (Mtx);
                                    if Bar_Exc then
                                       Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                                    end if;
                                    Atc_Check;
                                    return 0;
                                 end if;
                              end;
                           end if;
                           Do_Wait_Node := True;
                           Wait_Idx     := T_Idx;
                        else
                           if T_Kind = 0 and then T_Tgt /= 0 then
                              Pre_Node := Pre_Enqueue_Task_Requeue
                                (T_Tgt, T_Idx, Params, T_Abt, Cur_Mode, Cur_DL);
                           else
                              Pre_Node := 0;
                           end if;
                           Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                           Pir_Os_Mutex_Unlock (Mtx);
                           if Bar_Exc then
                              Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                           end if;
                           Cur_Kind := T_Kind;
                           Cur_Tgt  := T_Tgt;
                           Cur_Idx  := T_Idx;
                        end if;
                     end;
                  else
                     Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (Mtx);
                     if Bar_Exc then
                        Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                     end if;
                     Atc_Check;
                     return 1;
                  end if;
               elsif Cur_Mode = 1 then
                  -- Conditional protected entry call: barrier closed or queue non-empty
                  Pir_Os_Mutex_Unlock (Mtx);
                  Send_Req_Ack;
                  Atc_Check;
                  return 0;
               else
                  Do_Wait_Node := True;
                  Wait_Idx     := Cur_Idx;
               end if;

               if Do_Wait_Node then
                  Node := Alloc_Call_Node (Params);
                  if Abortable then
                     Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 1);
                  else
                     Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 0);
                  end if;
                  Ada_Pir_Store_I32 (Node + CN_OFF_CALL_MODE, Cur_Mode);
                  Ada_Pir_Store_I64 (Node + CN_OFF_DEADLINE, Cur_DL);

                  if not Set_Self_Cur_Call (Self, 2, Wait_Idx, Cur_Tgt, Node, Abortable, True) then
                     Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (Mtx);
                     Free_Addr (Node);
                     Send_Req_Ack;
                     Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
                  end if;

                  Prot_Queue_Enqueue (Cur_Tgt, Wait_Idx, Node);
                  -- RM 9.5.4(9): Acknowledge task requeue once call is queued on target PO
                  Send_Req_Ack;
                  -- Re-evaluate barriers right after enqueue to support E'Count barriers
                  Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                  -- RM 9.5.3(7): Do not drop a barrier exception raised after this node completed
                  if Bar_Exc and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_DONE_OK then
                     Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_PROT_PROG_ERR);
                  end if;

                  Ada_Pir_Store_I32
                    (Cur_Tgt + PROT_OFF_WAITERS,
                     Ada_Pir_Load_I32 (Cur_Tgt + PROT_OFF_WAITERS) + 1);

                  while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
                     exit when Wait_With_Atc_Deadline (Self, True, Cur_Tgt, Mtx, Cv, Node);
                  end loop;

                  Prot_Release_Waiter_Locked (Cur_Tgt);

                  St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
                  if St = CALL_REQUEUED then
                     declare
                        Req_Abt : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_ABORT);
                     begin
                        Cur_Kind := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
                        Cur_Tgt  := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
                        Cur_Idx  := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
                        Pre_Node := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_NODE);
                        if Req_Abt /= 0 then
                           Abortable := True;
                        else
                           Abortable := False;
                           Cur_Mode  := 0;
                        end if;
                        Pir_Os_Mutex_Unlock (Mtx);
                        -- Drain SIG_BUSY before freeing Node so concurrent Task_Abort cannot UAF!
                        Clear_Self_Cur_Call (Self);
                        Free_Addr (Node);
                     end;
                  else
                     return Finish_Call_Node (Self, Mtx, Node, St);
                  end if;
               end if;
            end;
         end if;
      end loop;
   end Do_Call_Loop_Ex;

   -- =========================================================================
   -- Masters, Tasks & Quiescence Termination (RM 9.2, 9.3, 9.7.1, 9.8)
   -- Strict top-down lock order: Master.Mtx -> Task.Mtx -> Child_Master.Mtx -> ...
   -- =========================================================================

   -- Recursively verify that every task in M (and all transitive child masters)
   -- is either terminated, waiting at an open terminate alternative, or waiting in
   -- Master_Leave for its own completed child masters. Caller holds M.Mtx.
   function Subtree_Is_Quiet_Locked (M : Long_Integer) return Boolean is
      U     : Long_Integer := Ada_Pir_Load_I64 (M + MST_OFF_TASK_HEAD);
      UMtx  : Long_Integer;
      St    : Integer;
      AtT   : Integer;
      InML  : Integer;
      CM    : Long_Integer;
      CMMtx : Long_Integer;
      Ok    : Boolean;
   begin
      while U /= 0 loop
         UMtx := Ada_Pir_Load_I64 (U + TCB_OFF_MTX);
         Pir_Os_Mutex_Lock (UMtx);
         St   := Ada_Pir_Load_I32 (U + TCB_OFF_STATE);
         AtT  := Ada_Pir_Load_I32 (U + TCB_OFF_AT_TERM);
         InML := Ada_Pir_Load_I32 (U + TCB_OFF_IN_MST_LEAVE);
         Ok   := True;
         if St < 2 then
            if AtT = 0 and then InML = 0 then
               Ok := False;
            else
               CM := Ada_Pir_Load_I64 (U + TCB_OFF_CHILD_MST);
               while CM /= 0 loop
                  CMMtx := Ada_Pir_Load_I64 (CM + MST_OFF_MTX);
                  Pir_Os_Mutex_Lock (CMMtx);
                  if not Subtree_Is_Quiet_Locked (CM) then
                     Ok := False;
                  end if;
                  Pir_Os_Mutex_Unlock (CMMtx);
                  exit when not Ok;
                  CM := Ada_Pir_Load_I64 (CM + MST_OFF_NEXT_CHILD);
               end loop;
            end if;
         end if;
         Pir_Os_Mutex_Unlock (UMtx);
         if not Ok then
            return False;
         end if;
         U := Ada_Pir_Load_I64 (U + TCB_OFF_NEXT_IN_MST);
      end loop;
      return True;
   end Subtree_Is_Quiet_Locked;

   -- Recursively wake all tasks waiting at open terminate alternatives in M and its
   -- descendant masters. Caller holds M.Mtx.
   procedure Wake_Subtree_Terminate_Locked (M : Long_Integer) is
      U     : Long_Integer := Ada_Pir_Load_I64 (M + MST_OFF_TASK_HEAD);
      UMtx  : Long_Integer;
      UCv   : Long_Integer;
      CM    : Long_Integer;
      CMMtx : Long_Integer;
   begin
      Ada_Pir_Store_I32 (M + MST_OFF_SHOULD_TERM, 1);
      while U /= 0 loop
         UMtx := Ada_Pir_Load_I64 (U + TCB_OFF_MTX);
         UCv  := Ada_Pir_Load_I64 (U + TCB_OFF_CV);
         Pir_Os_Mutex_Lock (UMtx);
         if Ada_Pir_Load_I32 (U + TCB_OFF_AT_TERM) /= 0 then
            Ada_Pir_Store_I32 (U + TCB_OFF_TERM_NOW, 1);
            Pir_Os_Cond_Broadcast (UCv);
         end if;
         CM := Ada_Pir_Load_I64 (U + TCB_OFF_CHILD_MST);
         while CM /= 0 loop
            CMMtx := Ada_Pir_Load_I64 (CM + MST_OFF_MTX);
            Pir_Os_Mutex_Lock (CMMtx);
            Wake_Subtree_Terminate_Locked (CM);
            Pir_Os_Mutex_Unlock (CMMtx);
            CM := Ada_Pir_Load_I64 (CM + MST_OFF_NEXT_CHILD);
         end loop;
         Pir_Os_Mutex_Unlock (UMtx);
         U := Ada_Pir_Load_I64 (U + TCB_OFF_NEXT_IN_MST);
      end loop;
   end Wake_Subtree_Terminate_Locked;

   -- Caller MUST hold Master.Mtx (and NO Task.Mtx).
   -- Checks whether the master has completed and every dependent task (including
   -- transitive dependents in nested masters) is quiet; if so, wakes terminate alts.
   procedure Master_Check_Quiescence_Locked (M : Long_Integer) is
   begin
      if Ada_Pir_Load_I32 (M + MST_OFF_COMPLETED_M) = 0 then
         return;
      end if;
      if Ada_Pir_Load_I32 (M + MST_OFF_SHOULD_TERM) /= 0 then
         return;
      end if;
      if not Subtree_Is_Quiet_Locked (M) then
         return;
      end if;
      Wake_Subtree_Terminate_Locked (M);
   end Master_Check_Quiescence_Locked;

   -- Walk ancestor masters upward (holding NO locks between steps!) and re-check quiescence
   -- on any completed ancestor master (RM 9.3(6) nested master termination).
   procedure Check_Ancestor_Masters_Quiescence (Start_M : Long_Integer) is
      Cur_M : Long_Integer := Start_M;
      PT    : Long_Integer;
      Anc_M : Long_Integer;
      AMtx  : Long_Integer;
      ACv   : Long_Integer;
   begin
      while Cur_M /= 0 loop
         PT := Ada_Pir_Load_I64 (Cur_M + MST_OFF_PARENT_TASK);
         exit when PT = 0;
         Anc_M := Ada_Pir_Load_I64 (PT + TCB_OFF_MASTER);
         exit when Anc_M = 0;
         AMtx := Ada_Pir_Load_I64 (Anc_M + MST_OFF_MTX);
         ACv  := Ada_Pir_Load_I64 (Anc_M + MST_OFF_CV);
         Pir_Os_Mutex_Lock (AMtx);
         Master_Check_Quiescence_Locked (Anc_M);
         Pir_Os_Cond_Broadcast (ACv);
         Pir_Os_Mutex_Unlock (AMtx);
         Cur_M := Anc_M;
      end loop;
   end Check_Ancestor_Masters_Quiescence;

   -- Wake all callers currently queued on T's entries with Tasking_Error.
   -- Caller MUST hold T.Mtx.
   procedure Fail_Task_Entry_Queues_Locked (T : Long_Integer) is
      Alloc_NE : constant Integer := Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE);
      Node     : Long_Integer;
   begin
      for I in 0 .. Alloc_NE - 1 loop
         loop
            Node := Task_Queue_Dequeue (T, I);
            exit when Node = 0;
            Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ABORTED);
            Notify_Node_Atc (Node, 2);
         end loop;
      end loop;
   end Fail_Task_Entry_Queues_Locked;

   -- Terminate an unactivated (state = 0) task. Caller MUST hold T.Mtx.
   procedure Terminate_Unactivated_Task_Locked (T : Long_Integer) is
   begin
      Atomic_Store_I32 (T + TCB_OFF_STATE, 2);
      Ada_Pir_Store_I32 (T + TCB_OFF_ACTIVATED, 1);
      Fail_Task_Entry_Queues_Locked (T);
      Pir_Os_Cond_Broadcast (Ada_Pir_Load_I64 (T + TCB_OFF_CV));
   end Terminate_Unactivated_Task_Locked;

   procedure Dec_Master_Term_Wait (Master : Long_Integer) is
      MMtx : Long_Integer;
      MCv  : Long_Integer;
      TW   : Integer;
   begin
      if Master = 0 then
         return;
      end if;
      MMtx := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
      MCv  := Ada_Pir_Load_I64 (Master + MST_OFF_CV);
      Pir_Os_Mutex_Lock (MMtx);
      TW := Ada_Pir_Load_I32 (Master + MST_OFF_TERM_WAIT);
      if TW > 0 then
         Ada_Pir_Store_I32 (Master + MST_OFF_TERM_WAIT, TW - 1);
      end if;
      Pir_Os_Cond_Broadcast (MCv);
      Pir_Os_Mutex_Unlock (MMtx);
   end Dec_Master_Term_Wait;

   -- Notify owning master and ancestor masters that a task completed.
   -- Caller MUST NOT hold any Task.Mtx or Master.Mtx.
   procedure Notify_Master_Completed (Master : Long_Integer; Dec_Term_Wait : Boolean) is
      MMtx : Long_Integer;
      MCv  : Long_Integer;
      TW   : Integer;
   begin
      if Master = 0 then
         return;
      end if;
      MMtx := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
      MCv  := Ada_Pir_Load_I64 (Master + MST_OFF_CV);
      Pir_Os_Mutex_Lock (MMtx);
      Ada_Pir_Store_I32
        (Master + MST_OFF_COMPLETED,
         Ada_Pir_Load_I32 (Master + MST_OFF_COMPLETED) + 1);
      if Dec_Term_Wait then
         TW := Ada_Pir_Load_I32 (Master + MST_OFF_TERM_WAIT);
         if TW > 0 then
            Ada_Pir_Store_I32 (Master + MST_OFF_TERM_WAIT, TW - 1);
         end if;
      end if;
      Master_Check_Quiescence_Locked (Master);
      Pir_Os_Cond_Broadcast (MCv);
      Pir_Os_Mutex_Unlock (MMtx);
      Check_Ancestor_Masters_Quiescence (Master);
   end Notify_Master_Completed;

   function Init_Master_Raw (Parent_Task : Long_Integer) return Long_Integer is
      M    : constant Long_Integer := Alloc_Addr (MST_SIZE);
      SMtx : Long_Integer;
   begin
      Ada_Pir_Store_I64 (M + MST_OFF_MTX,         Pir_Os_Mutex_New (0));
      Ada_Pir_Store_I64 (M + MST_OFF_CV,          Pir_Os_Cond_New);
      Ada_Pir_Store_I64 (M + MST_OFF_TASK_HEAD,   0);
      Ada_Pir_Store_I32 (M + MST_OFF_TOTAL,       0);
      Ada_Pir_Store_I32 (M + MST_OFF_COMPLETED,   0);
      Ada_Pir_Store_I32 (M + MST_OFF_TERM_WAIT,   0);
      Ada_Pir_Store_I32 (M + MST_OFF_COMPLETED_M, 0);
      Ada_Pir_Store_I32 (M + MST_OFF_SHOULD_TERM, 0);
      Ada_Pir_Store_I32 (M + MST_OFF_ACTIVATED,   0);
      Ada_Pir_Store_I64 (M + MST_OFF_PARENT_TASK, Parent_Task);
      Ada_Pir_Store_I64 (M + MST_OFF_NEXT_CHILD,  0);
      if Parent_Task /= 0 then
         SMtx := Ada_Pir_Load_I64 (Parent_Task + TCB_OFF_MTX);
         Pir_Os_Mutex_Lock (SMtx);
         Ada_Pir_Store_I64 (M + MST_OFF_NEXT_CHILD, Ada_Pir_Load_I64 (Parent_Task + TCB_OFF_CHILD_MST));
         Ada_Pir_Store_I64 (Parent_Task + TCB_OFF_CHILD_MST, M);
         Pir_Os_Mutex_Unlock (SMtx);
      end if;
      return M;
   end Init_Master_Raw;

   function Master_Enter return Long_Integer is
   begin
      return Init_Master_Raw (Ada_Pir_Tls_Get (TLS_CURRENT_TASK));
   end Master_Enter;

   function Master_Env return Long_Integer is
      Mtx : constant Long_Integer := Ada_Pir_Get_Rt_Mutex (RT_MTX_CONC, 0);
      Res : Long_Integer;
   begin
      Pir_Os_Mutex_Lock (Mtx);
      if Env_Master_Ptr = 0 then
         -- Environment master NEVER has a parent task (RM 9.3)
         Env_Master_Ptr := Init_Master_Raw (0);
      end if;
      Res := Env_Master_Ptr;
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Master_Env;

   function Task_Create_Ex
     (Master, Body_Fn, Env, Disc : Long_Integer;
      Num_Entries                : Integer) return Long_Integer
   is
      T        : constant Long_Integer := Alloc_Addr (TCB_SIZE);
      Alloc_NE : Integer := Num_Entries;
      Qs       : Long_Integer;
      Open_Arr : Long_Integer;
      Mtx      : Long_Integer;
   begin
      if Alloc_NE <= 0 then
         Alloc_NE := 1;
      end if;
      Qs       := Pir_Os_Calloc (Long_Integer (Alloc_NE), EQ_SIZE);
      Open_Arr := Pir_Os_Calloc (Long_Integer (Alloc_NE), 1);

      Ada_Pir_Memset (T, 0, TCB_SIZE);
      Ada_Pir_Store_I64 (T + TCB_OFF_MTX,         Pir_Os_Mutex_New (0));
      Ada_Pir_Store_I64 (T + TCB_OFF_CV,          Pir_Os_Cond_New);
      Ada_Pir_Store_I64 (T + TCB_OFF_BODY_FN,     Body_Fn);
      Ada_Pir_Store_I64 (T + TCB_OFF_ENV,         Env);
      Ada_Pir_Store_I64 (T + TCB_OFF_MASTER,      Master);
      Ada_Pir_Store_I64 (T + TCB_OFF_DISC,        Disc);
      Ada_Pir_Store_I64 (T + TCB_OFF_QUEUES,      Qs);
      Ada_Pir_Store_I64 (T + TCB_OFF_OPEN_ARR,    Open_Arr);
      Ada_Pir_Store_I32 (T + TCB_OFF_ALLOC_NE,    Alloc_NE);
      Ada_Pir_Store_I32 (T + TCB_OFF_NUM_ENTRIES, Num_Entries);

      if Master /= 0 then
         Mtx := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
         Pir_Os_Mutex_Lock (Mtx);
         Ada_Pir_Store_I64 (T + TCB_OFF_NEXT_IN_MST, Ada_Pir_Load_I64 (Master + MST_OFF_TASK_HEAD));
         Ada_Pir_Store_I64 (Master + MST_OFF_TASK_HEAD, T);
         Ada_Pir_Store_I32 (Master + MST_OFF_TOTAL, Ada_Pir_Load_I32 (Master + MST_OFF_TOTAL) + 1);
         Pir_Os_Mutex_Unlock (Mtx);
      end if;
      return T;
   end Task_Create_Ex;

   function Task_Create
     (Master, Body_Fn, Env : Long_Integer;
      Num_Entries          : Integer) return Long_Integer is
   begin
      return Task_Create_Ex (Master, Body_Fn, Env, 0, Num_Entries);
   end Task_Create;

   function Task_Disc (Task_Ptr : Long_Integer) return Long_Integer is
   begin
      if Task_Ptr = 0 then
         return 0;
      end if;
      return Ada_Pir_Load_I64 (Task_Ptr + TCB_OFF_DISC);
   end Task_Disc;

   -- Record optional local task-type ABE flag address on TCB (checked at activation, RM 9.2(4))
   procedure Task_Set_Elab_Flag (T : Long_Integer; Flag_Ptr : Long_Integer);
   pragma Export (C, Task_Set_Elab_Flag, "__ada_task_set_elab_flag");

   procedure Task_Set_Elab_Flag (T : Long_Integer; Flag_Ptr : Long_Integer) is
   begin
      if T /= 0 then
         Ada_Pir_Store_I64 (T + TCB_OFF_ELAB_FLAG, Flag_Ptr);
      end if;
   end Task_Set_Elab_Flag;

   -- Activate a single task (used by allocators `new T` and library-level single tasks
   -- so sibling tasks in the same master whose declarative part has not yet finished
   -- are NOT prematurely activated — RM 9.2(3)-(5)!).
   procedure Task_Activate_One (T : Long_Integer);
   pragma Export (C, Task_Activate_One, "__ada_task_activate");

   procedure Task_Activate_One (T : Long_Integer) is
      TM     : Long_Integer;
      TCv    : Long_Integer;
      Thr    : Long_Integer;
      Flag_P : Long_Integer;
      Master : Long_Integer := 0;
      Failed : Boolean := False;
      Is_ABE : Boolean := False;
   begin
      if T = 0 then
         return;
      end if;
      TM  := Ada_Pir_Load_I64 (T + TCB_OFF_MTX);
      TCv := Ada_Pir_Load_I64 (T + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (TM);
      if Ada_Pir_Load_I32 (T + TCB_OFF_STATE) = 0 then
         if Atomic_Load_I32 (T + TCB_OFF_ABNORMAL) = 0 then
            Flag_P := Ada_Pir_Load_I64 (T + TCB_OFF_ELAB_FLAG);
            if Flag_P /= 0 and then Ada_Pir_Load_U8 (Flag_P) = 0 then
               -- RM 9.2(4): Task body not yet elaborated -> terminate & raise Program_Error
               Terminate_Unactivated_Task_Locked (T);
               Master := Ada_Pir_Load_I64 (T + TCB_OFF_MASTER);
               Is_ABE := True;
            else
               Ada_Pir_Store_I32 (T + TCB_OFF_STATE, 1);
               Thr := Pir_Os_Thread_Spawn (Ada_Pir_Task_Trampoline_Addr, T, 0, 0);
               Ada_Pir_Store_I64 (T + TCB_OFF_THREAD, Thr);
            end if;
         end if;
      end if;
      if Is_ABE then
         Pir_Os_Mutex_Unlock (TM);
         Notify_Master_Completed (Master, False);
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;
      while Ada_Pir_Load_I32 (T + TCB_OFF_ACTIVATED) = 0
        and then Ada_Pir_Load_I32 (T + TCB_OFF_STATE) < 2
      loop
         Pir_Os_Cond_Wait (TCv, TM);
      end loop;
      if Ada_Pir_Load_I32 (T + TCB_OFF_ACT_FAILED) /= 0 then
         -- Clear after consuming so Master_Activate does not double-report this failure
         Ada_Pir_Store_I32 (T + TCB_OFF_ACT_FAILED, 0);
         Failed := True;
      end if;
      Pir_Os_Mutex_Unlock (TM);
      if Failed then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;
   end Task_Activate_One;

   procedure Master_Activate (Master : Long_Integer) is
      Mtx        : Long_Integer;
      Head       : Long_Integer;
      T          : Long_Integer;
      TM         : Long_Integer;
      TCv        : Long_Integer;
      Thr        : Long_Integer;
      Flag_P     : Long_Integer;
      Any_Failed : Boolean := False;
      Any_ABE    : Boolean := False;
   begin
      if Master = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Store_I32 (Master + MST_OFF_ACTIVATED, 1);
      Head := Ada_Pir_Load_I64 (Master + MST_OFF_TASK_HEAD);
      T := Head;
      while T /= 0 loop
         TM  := Ada_Pir_Load_I64 (T + TCB_OFF_MTX);
         TCv := Ada_Pir_Load_I64 (T + TCB_OFF_CV);
         Pir_Os_Mutex_Lock (TM);
         if Ada_Pir_Load_I32 (T + TCB_OFF_STATE) = 0
           and then Atomic_Load_I32 (T + TCB_OFF_ABNORMAL) = 0
         then
            Flag_P := Ada_Pir_Load_I64 (T + TCB_OFF_ELAB_FLAG);
            if Flag_P /= 0 and then Ada_Pir_Load_U8 (Flag_P) = 0 then
               -- RM 9.2(4): Task body not yet elaborated -> terminate & raise Program_Error
               Terminate_Unactivated_Task_Locked (T);
               Ada_Pir_Store_I32
                 (Master + MST_OFF_COMPLETED,
                  Ada_Pir_Load_I32 (Master + MST_OFF_COMPLETED) + 1);
               Any_ABE := True;
            else
               Ada_Pir_Store_I32 (T + TCB_OFF_STATE, 1);
               Thr := Pir_Os_Thread_Spawn (Ada_Pir_Task_Trampoline_Addr, T, 0, 0);
               Ada_Pir_Store_I64 (T + TCB_OFF_THREAD, Thr);
            end if;
         end if;
         Pir_Os_Mutex_Unlock (TM);
         T := Ada_Pir_Load_I64 (T + TCB_OFF_NEXT_IN_MST);
      end loop;
      -- Release Master.Mtx BEFORE waiting on child activation so failing children can
      -- acquire Master.Mtx inside Task_Completed without deadlock!
      Pir_Os_Mutex_Unlock (Mtx);

      -- Wait for all sibling tasks to finish activation (RM 9.2(5))
      T := Head;
      while T /= 0 loop
         TM  := Ada_Pir_Load_I64 (T + TCB_OFF_MTX);
         TCv := Ada_Pir_Load_I64 (T + TCB_OFF_CV);
         Pir_Os_Mutex_Lock (TM);
         while Ada_Pir_Load_I32 (T + TCB_OFF_ACTIVATED) = 0
           and then Ada_Pir_Load_I32 (T + TCB_OFF_STATE) < 2
         loop
            Pir_Os_Cond_Wait (TCv, TM);
         end loop;
         if Ada_Pir_Load_I32 (T + TCB_OFF_ACT_FAILED) /= 0 then
            Ada_Pir_Store_I32 (T + TCB_OFF_ACT_FAILED, 0);
            Any_Failed := True;
         end if;
         Pir_Os_Mutex_Unlock (TM);
         T := Ada_Pir_Load_I64 (T + TCB_OFF_NEXT_IN_MST);
      end loop;

      if Any_ABE then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      elsif Any_Failed then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;
   end Master_Activate;

   procedure Master_Leave (Master : Long_Integer) is
      Mtx         : Long_Integer;
      MCv         : Long_Integer;
      Parent_Task : Long_Integer;
      T           : Long_Integer;
      Nxt         : Long_Integer;
      TM          : Long_Integer;
      Thr         : Long_Integer;
      Rc          : Integer;
      pragma Unreferenced (Rc);
   begin
      if Master = 0 then
         return;
      end if;
      Mtx         := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
      MCv         := Ada_Pir_Load_I64 (Master + MST_OFF_CV);
      Parent_Task := Ada_Pir_Load_I64 (Master + MST_OFF_PARENT_TASK);

      if Parent_Task /= 0 then
         declare
            PMtx : constant Long_Integer := Ada_Pir_Load_I64 (Parent_Task + TCB_OFF_MTX);
         begin
            Pir_Os_Mutex_Lock (PMtx);
            Ada_Pir_Store_I32 (Parent_Task + TCB_OFF_IN_MST_LEAVE, 1);
            Pir_Os_Mutex_Unlock (PMtx);
         end;
      end if;

      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Store_I32 (Master + MST_OFF_COMPLETED_M, 1);

      -- Mark any never-activated tasks (exception during declarative part BEFORE
      -- Master_Activate ran) as terminated and wake queued callers with Tasking_Error
      -- (RM 9.2(5), 9.3). Do NOT kill state=0 tasks once Master_Activate has run, as
      -- active dependent tasks may concurrently be between Task_Create and Task_Activate_One!
      if Ada_Pir_Load_I32 (Master + MST_OFF_ACTIVATED) = 0 then
         T := Ada_Pir_Load_I64 (Master + MST_OFF_TASK_HEAD);
         while T /= 0 loop
            TM := Ada_Pir_Load_I64 (T + TCB_OFF_MTX);
            Pir_Os_Mutex_Lock (TM);
            if Ada_Pir_Load_I32 (T + TCB_OFF_STATE) = 0 then
               Terminate_Unactivated_Task_Locked (T);
               Ada_Pir_Store_I32 (Master + MST_OFF_COMPLETED, Ada_Pir_Load_I32 (Master + MST_OFF_COMPLETED) + 1);
            end if;
            Pir_Os_Mutex_Unlock (TM);
            T := Ada_Pir_Load_I64 (T + TCB_OFF_NEXT_IN_MST);
         end loop;
      end if;

      -- Check ancestor masters if this task just entered Master_Leave
      if Parent_Task /= 0 then
         Pir_Os_Mutex_Unlock (Mtx);
         Check_Ancestor_Masters_Quiescence (Master);
         Pir_Os_Mutex_Lock (Mtx);
      end if;

      -- Wait for all dependent tasks to complete (triggering terminate alternatives on quiescence)
      while Ada_Pir_Load_I32 (Master + MST_OFF_COMPLETED) < Ada_Pir_Load_I32 (Master + MST_OFF_TOTAL) loop
         Master_Check_Quiescence_Locked (Master);
         if Ada_Pir_Load_I32 (Master + MST_OFF_COMPLETED) >= Ada_Pir_Load_I32 (Master + MST_OFF_TOTAL) then
            exit;
         end if;
         Pir_Os_Cond_Wait (MCv, Mtx);
      end loop;
      Pir_Os_Mutex_Unlock (Mtx);

      -- Unlink Master from Parent_Task's child_mst list BEFORE joining/freeing any
      -- dependent TCB so concurrent ancestor quiescence walks cannot dereference
      -- freed TCBs in Master.Task_Head.
      if Parent_Task /= 0 then
         declare
            PMtx : constant Long_Integer := Ada_Pir_Load_I64 (Parent_Task + TCB_OFF_MTX);
            Prev : Long_Integer := 0;
            Cur  : Long_Integer;
         begin
            Pir_Os_Mutex_Lock (PMtx);
            Ada_Pir_Store_I32 (Parent_Task + TCB_OFF_IN_MST_LEAVE, 0);
            Cur := Ada_Pir_Load_I64 (Parent_Task + TCB_OFF_CHILD_MST);
            while Cur /= 0 loop
               if Cur = Master then
                  if Prev = 0 then
                     Ada_Pir_Store_I64 (Parent_Task + TCB_OFF_CHILD_MST, Ada_Pir_Load_I64 (Cur + MST_OFF_NEXT_CHILD));
                  else
                     Ada_Pir_Store_I64 (Prev + MST_OFF_NEXT_CHILD, Ada_Pir_Load_I64 (Cur + MST_OFF_NEXT_CHILD));
                  end if;
                  exit;
               end if;
               Prev := Cur;
               Cur  := Ada_Pir_Load_I64 (Cur + MST_OFF_NEXT_CHILD);
            end loop;
            Pir_Os_Mutex_Unlock (PMtx);
         end;
      end if;

      -- Join all dependent threads BEFORE freeing any sibling TCB or Master
      T := Ada_Pir_Load_I64 (Master + MST_OFF_TASK_HEAD);
      while T /= 0 loop
         Thr := Ada_Pir_Load_I64 (T + TCB_OFF_THREAD);
         if Thr /= 0 then
            Rc := Pir_Os_Thread_Join (Thr);
         end if;
         T := Ada_Pir_Load_I64 (T + TCB_OFF_NEXT_IN_MST);
      end loop;

      -- Free all dependent TCB resources now that every thread has exited
      T := Ada_Pir_Load_I64 (Master + MST_OFF_TASK_HEAD);
      while T /= 0 loop
         Nxt := Ada_Pir_Load_I64 (T + TCB_OFF_NEXT_IN_MST);
         Free_Addr (Ada_Pir_Load_I64 (T + TCB_OFF_QUEUES));
         Free_Addr (Ada_Pir_Load_I64 (T + TCB_OFF_OPEN_ARR));
         Pir_Os_Cond_Free (Ada_Pir_Load_I64 (T + TCB_OFF_CV));
         Pir_Os_Mutex_Free (Ada_Pir_Load_I64 (T + TCB_OFF_MTX));
         Free_Addr (T);
         T := Nxt;
      end loop;

      Pir_Os_Cond_Free (MCv);
      Pir_Os_Mutex_Free (Mtx);
      Free_Addr (Master);
   end Master_Leave;

   procedure Task_Activated (Self : Long_Integer) is
      Mtx : Long_Integer;
      Cv  : Long_Integer;
   begin
      if Self = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Store_I32 (Self + TCB_OFF_ACTIVATED, 1);
      Pir_Os_Cond_Broadcast (Cv);
      Pir_Os_Mutex_Unlock (Mtx);
   end Task_Activated;

   -- Mark task body completed BEFORE waiting for dependent tasks in Master_Leave
   -- (RM 9.3(5), 9.5.3(7), 9.9(2)-(3): completed-but-unterminated task is NOT callable,
   -- NOT yet terminated, and all calls to its entries raise Tasking_Error).
   procedure Task_Body_Completed (Self : Long_Integer);
   pragma Export (C, Task_Body_Completed, "__ada_task_body_completed");

   procedure Task_Body_Completed (Self : Long_Integer) is
      Mtx : Long_Integer;
      Cv  : Long_Integer;
   begin
      if Self = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (Mtx);
      Atomic_Store_I32 (Self + TCB_OFF_BODY_DONE, 1);
      Clear_Open_Entries (Self);
      Fail_Task_Entry_Queues_Locked (Self);
      Pir_Os_Cond_Broadcast (Cv);
      Pir_Os_Mutex_Unlock (Mtx);
   end Task_Body_Completed;

   procedure Task_Completed (Self : Long_Integer) is
      Mtx         : Long_Integer;
      Cv          : Long_Integer;
      Master      : Long_Integer;
      Was_At_Term : Integer;
   begin
      if Self = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (Mtx);
      -- Idempotent: Task_Completed may be invoked both at task body epilogue and in Task_Trampoline
      if Ada_Pir_Load_I32 (Self + TCB_OFF_STATE) = 2 then
         Pir_Os_Mutex_Unlock (Mtx);
         return;
      end if;
      if Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
         Ada_Pir_Atc_Active_Delta (-1);
      end if;
      if Ada_Pir_Load_I32 (Self + TCB_OFF_ACTIVATED) = 0 then
         Ada_Pir_Store_I32 (Self + TCB_OFF_ACT_FAILED, 1);
      end if;
      Ada_Pir_Store_I32 (Self + TCB_OFF_ACTIVATED, 1);
      Atomic_Store_I32 (Self + TCB_OFF_STATE, 2);
      Was_At_Term := Ada_Pir_Load_I32 (Self + TCB_OFF_AT_TERM);
      Ada_Pir_Store_I32 (Self + TCB_OFF_AT_TERM, 0);
      Clear_Open_Entries (Self);

      -- Wake all callers still queued on any entry with Tasking_Error (CALL_ABORTED)
      Fail_Task_Entry_Queues_Locked (Self);

      Master := Ada_Pir_Load_I64 (Self + TCB_OFF_MASTER);
      Pir_Os_Cond_Broadcast (Cv);
      Pir_Os_Mutex_Unlock (Mtx);

      -- Notify owning master and ancestor masters (strictly AFTER releasing Self.Mtx!)
      Notify_Master_Completed (Master, Was_At_Term /= 0);
   end Task_Completed;

   -- Heap-linked cancellation record for descendant entry-call cancellation after
   -- releasing all master/task locks (40 bytes: next(0), task(8), tgt(16), node(24), kind(32)).
   CANCEL_REC_SIZE : constant := 40;

   procedure Push_Abort_Cancel_Locked
     (T           : Long_Integer;
      Cancel_Head : in out Long_Integer)
   is
      CK    : constant Integer      := Ada_Pir_Load_I32 (T + TCB_OFF_CUR_CALL_KIND);
      CTgt  : constant Long_Integer := Ada_Pir_Load_I64 (T + TCB_OFF_CUR_CALL_TGT);
      CNode : constant Long_Integer := Ada_Pir_Load_I64 (T + TCB_OFF_CUR_CALL_NODE);
      CAbt  : constant Integer      := Ada_Pir_Load_I32 (T + TCB_OFF_CUR_CALL_ABT);
      Rec   : Long_Integer;
   begin
      -- Do NOT cancel calls requeued without abort (CAbt = 0, RM 9.5.4(11) / 9.8(12))!
      if CAbt /= 0 and then (CK = 1 or else CK = 2) and then CTgt /= 0 and then CNode /= 0 then
         -- Pin T's Call_Node via SIG_BUSY while T.Mtx is held so Clear_Self_Cur_Call
         -- cannot free CNode until Cancel_Queued_Call finishes!
         Ada_Pir_Store_I32
           (T + TCB_OFF_SIG_BUSY,
            Ada_Pir_Load_I32 (T + TCB_OFF_SIG_BUSY) + 1);
         Rec := Alloc_Addr (CANCEL_REC_SIZE);
         Ada_Pir_Store_I64 (Rec + 0,  Cancel_Head);
         Ada_Pir_Store_I64 (Rec + 8,  T);
         Ada_Pir_Store_I64 (Rec + 16, CTgt);
         Ada_Pir_Store_I64 (Rec + 24, CNode);
         Ada_Pir_Store_I32 (Rec + 32, CK);
         Cancel_Head := Rec;
      end if;
   end Push_Abort_Cancel_Locked;

   procedure Cancel_Queued_Call
     (Task_P : Long_Integer;
      Kind   : Integer;
      Tgt    : Long_Integer;
      Node   : Long_Integer)
   is
      TMtx : Long_Integer;
      TCv  : Long_Integer;
      SMtx : Long_Integer;
      SCv  : Long_Integer;
   begin
      if Kind = 1 then
         TMtx := Ada_Pir_Load_I64 (Tgt + TCB_OFF_MTX);
         TCv  := Ada_Pir_Load_I64 (Tgt + TCB_OFF_CV);
         Pir_Os_Mutex_Lock (TMtx);
         if Ada_Pir_Load_I32 (Node + CN_OFF_ABORTABLE) /= 0
           and then Task_Queue_Remove (Tgt, Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX), Node)
         then
            Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_CANCELLED_ABORT);
            Pir_Os_Cond_Broadcast (TCv);
         end if;
         Pir_Os_Mutex_Unlock (TMtx);
      elsif Kind = 2 then
         TMtx := Ada_Pir_Load_I64 (Tgt + PROT_OFF_MTX);
         TCv  := Ada_Pir_Load_I64 (Tgt + PROT_OFF_CV);
         Pir_Os_Mutex_Lock (TMtx);
         if Ada_Pir_Load_I32 (Node + CN_OFF_ABORTABLE) /= 0
           and then Prot_Queue_Remove (Tgt, Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX), Node)
         then
            Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_CANCELLED_ABORT);
            Pir_Os_Cond_Broadcast (TCv);
         end if;
         Pir_Os_Mutex_Unlock (TMtx);
      end if;

      SMtx := Ada_Pir_Load_I64 (Task_P + TCB_OFF_MTX);
      SCv  := Ada_Pir_Load_I64 (Task_P + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (SMtx);
      Ada_Pir_Store_I32
        (Task_P + TCB_OFF_SIG_BUSY,
         Ada_Pir_Load_I32 (Task_P + TCB_OFF_SIG_BUSY) - 1);
      Pir_Os_Cond_Broadcast (SCv);
      Pir_Os_Mutex_Unlock (SMtx);
   end Cancel_Queued_Call;

   -- Recursively mark all descendant tasks in T's child masters abnormal (RM 9.8(4))
   -- and collect their active abortable queued entry calls for lock-order-safe cancellation.
   -- Caller MUST hold T.Mtx (strict top-down order: T.Mtx -> CM.Mtx -> CT.Mtx -> ...).
   procedure Abort_Descendants_Locked
     (T           : Long_Integer;
      Cancel_Head : in out Long_Integer)
   is
      CM    : Long_Integer := Ada_Pir_Load_I64 (T + TCB_OFF_CHILD_MST);
      CMMtx : Long_Integer;
      CMCv  : Long_Integer;
      CT    : Long_Integer;
      CTMtx : Long_Integer;
      CTCv  : Long_Integer;
   begin
      while CM /= 0 loop
         CMMtx := Ada_Pir_Load_I64 (CM + MST_OFF_MTX);
         CMCv  := Ada_Pir_Load_I64 (CM + MST_OFF_CV);
         Pir_Os_Mutex_Lock (CMMtx);
         CT := Ada_Pir_Load_I64 (CM + MST_OFF_TASK_HEAD);
         while CT /= 0 loop
            CTMtx := Ada_Pir_Load_I64 (CT + TCB_OFF_MTX);
            CTCv  := Ada_Pir_Load_I64 (CT + TCB_OFF_CV);
            Pir_Os_Mutex_Lock (CTMtx);
            if Ada_Pir_Load_I32 (CT + TCB_OFF_STATE) = 1
              and then Atomic_Load_I32 (CT + TCB_OFF_ABNORMAL) = 0
            then
               Ada_Pir_Atc_Active_Delta (1);
            end if;
            Atomic_Store_I32 (CT + TCB_OFF_ABNORMAL, 1);
            if Ada_Pir_Load_I32 (CT + TCB_OFF_STATE) = 0 then
               -- RM 9.2(5), 9.8(16): pre-activation abort terminates without raising Tasking_Error
               Terminate_Unactivated_Task_Locked (CT);
               Ada_Pir_Store_I32 (CM + MST_OFF_COMPLETED, Ada_Pir_Load_I32 (CM + MST_OFF_COMPLETED) + 1);
            else
               Push_Abort_Cancel_Locked (CT, Cancel_Head);
               Pir_Os_Cond_Broadcast (CTCv);
            end if;
            Abort_Descendants_Locked (CT, Cancel_Head);
            Pir_Os_Mutex_Unlock (CTMtx);
            CT := Ada_Pir_Load_I64 (CT + TCB_OFF_NEXT_IN_MST);
         end loop;
         Pir_Os_Cond_Broadcast (CMCv);
         Pir_Os_Mutex_Unlock (CMMtx);
         CM := Ada_Pir_Load_I64 (CM + MST_OFF_NEXT_CHILD);
      end loop;
   end Abort_Descendants_Locked;

   procedure Task_Abort (Task_Ptr : Long_Integer) is
      Mtx         : Long_Integer;
      Cv          : Long_Integer;
      Master      : Long_Integer := 0;
      Cancel_Head : Long_Integer := 0;
      Cur         : Long_Integer;
      Nxt         : Long_Integer;
   begin
      if Task_Ptr = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Task_Ptr + TCB_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Task_Ptr + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (Mtx);
      if Ada_Pir_Load_I32 (Task_Ptr + TCB_OFF_STATE) = 1
        and then Atomic_Load_I32 (Task_Ptr + TCB_OFF_ABNORMAL) = 0
      then
         Ada_Pir_Atc_Active_Delta (1);
      end if;
      Atomic_Store_I32 (Task_Ptr + TCB_OFF_ABNORMAL, 1);

      -- RM 9.2(5), 9.8(15-16): Aborting a task before it is activated immediately terminates
      -- it without raising Tasking_Error in the activator.
      if Ada_Pir_Load_I32 (Task_Ptr + TCB_OFF_STATE) = 0 then
         Terminate_Unactivated_Task_Locked (Task_Ptr);
         Master := Ada_Pir_Load_I64 (Task_Ptr + TCB_OFF_MASTER);
         Pir_Os_Mutex_Unlock (Mtx);
         Notify_Master_Completed (Master, False);
         return;
      end if;

      Push_Abort_Cancel_Locked (Task_Ptr, Cancel_Head);
      Pir_Os_Cond_Broadcast (Cv);
      -- RM 9.8(4): Aborting a task also aborts all tasks that depend on it
      Abort_Descendants_Locked (Task_Ptr, Cancel_Head);
      Pir_Os_Mutex_Unlock (Mtx);

      -- Cancel all collected queued entry calls strictly after releasing task/master locks
      Cur := Cancel_Head;
      while Cur /= 0 loop
         Nxt := Ada_Pir_Load_I64 (Cur + 0);
         Cancel_Queued_Call
           (Task_P => Ada_Pir_Load_I64 (Cur + 8),
            Kind   => Ada_Pir_Load_I32 (Cur + 32),
            Tgt    => Ada_Pir_Load_I64 (Cur + 16),
            Node   => Ada_Pir_Load_I64 (Cur + 24));
         Free_Addr (Cur);
         Cur := Nxt;
      end loop;

      -- RM 9.8(20): Self-abort takes effect before abort statement returns (unless deferred)
      if Task_Ptr = Task_Self then
         Atc_Check;
      end if;
   end Task_Abort;

   function Task_Self return Long_Integer is
   begin
      return Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
   end Task_Self;

   function Get_Env_Task_Sentinel return Long_Integer is
      Mtx : constant Long_Integer := Ada_Pir_Get_Rt_Mutex (RT_MTX_CONC, 0);
      Res : Long_Integer;
   begin
      Pir_Os_Mutex_Lock (Mtx);
      if Env_Task_Sentinel = 0 then
         Env_Task_Sentinel := Alloc_Addr (TCB_SIZE);
         Ada_Pir_Memset (Env_Task_Sentinel, 0, TCB_SIZE);
         Ada_Pir_Store_I32 (Env_Task_Sentinel + TCB_OFF_STATE,     1);
         Ada_Pir_Store_I32 (Env_Task_Sentinel + TCB_OFF_ACTIVATED, 1);
      end if;
      Res := Env_Task_Sentinel;
      Pir_Os_Mutex_Unlock (Mtx);
      return Res;
   end Get_Env_Task_Sentinel;

   function Task_Current_Id return Long_Integer is
      Self : constant Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
   begin
      if Self /= 0 then
         return Self;
      end if;
      return Get_Env_Task_Sentinel;
   end Task_Current_Id;

   function Task_Id_Terminated (Task_Ptr : Long_Integer) return Boolean is
   begin
      if Task_Ptr = 0 then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;
      if Env_Task_Sentinel /= 0 and then Task_Ptr = Env_Task_Sentinel then
         return False;
      end if;
      return Task_Terminated (Task_Ptr) /= 0;
   end Task_Id_Terminated;

   function Task_Id_Callable (Task_Ptr : Long_Integer) return Boolean is
   begin
      if Task_Ptr = 0 then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;
      if Env_Task_Sentinel /= 0 and then Task_Ptr = Env_Task_Sentinel then
         return True;
      end if;
      return Task_Callable (Task_Ptr) /= 0;
   end Task_Id_Callable;

   procedure Task_Id_Abort (Task_Ptr : Long_Integer) is
   begin
      if Task_Ptr = 0 then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;
      if Env_Task_Sentinel /= 0 and then Task_Ptr = Env_Task_Sentinel then
         Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
      end if;
      Task_Abort (Task_Ptr);
   end Task_Id_Abort;

   function Task_Id_Image (Task_Ptr : Long_Integer; Out_Len : Long_Integer) return Long_Integer is
      Buf  : Long_Integer;
      Hex  : array (1 .. 16) of Integer;
      HLen : Integer := 0;
      V    : Long_Integer;
      D    : Integer;
      Len  : Long_Integer;
   begin
      if Task_Ptr = 0 then
         -- "null_task_id" (12 bytes)
         Buf := Ss_Alloc_Addr (12, 1);
         Ada_Pir_Store_U8 (Buf + 0,  110); -- n
         Ada_Pir_Store_U8 (Buf + 1,  117); -- u
         Ada_Pir_Store_U8 (Buf + 2,  108); -- l
         Ada_Pir_Store_U8 (Buf + 3,  108); -- l
         Ada_Pir_Store_U8 (Buf + 4,  95);  -- _
         Ada_Pir_Store_U8 (Buf + 5,  116); -- t
         Ada_Pir_Store_U8 (Buf + 6,  97);  -- a
         Ada_Pir_Store_U8 (Buf + 7,  115); -- s
         Ada_Pir_Store_U8 (Buf + 8,  107); -- k
         Ada_Pir_Store_U8 (Buf + 9,  95);  -- _
         Ada_Pir_Store_U8 (Buf + 10, 105); -- i
         Ada_Pir_Store_U8 (Buf + 11, 100); -- d
         Len := 12;
      elsif Env_Task_Sentinel /= 0 and then Task_Ptr = Env_Task_Sentinel then
         -- "main_task" (9 bytes)
         Buf := Ss_Alloc_Addr (9, 1);
         Ada_Pir_Store_U8 (Buf + 0, 109); -- m
         Ada_Pir_Store_U8 (Buf + 1, 97);  -- a
         Ada_Pir_Store_U8 (Buf + 2, 105); -- i
         Ada_Pir_Store_U8 (Buf + 3, 110); -- n
         Ada_Pir_Store_U8 (Buf + 4, 95);  -- _
         Ada_Pir_Store_U8 (Buf + 5, 116); -- t
         Ada_Pir_Store_U8 (Buf + 6, 97);  -- a
         Ada_Pir_Store_U8 (Buf + 7, 115); -- s
         Ada_Pir_Store_U8 (Buf + 8, 107); -- k
         Len := 9;
      else
         -- "task_<hex>"
         V := Task_Ptr;
         if V < 0 then
            V := -V;
         end if;
         if V = 0 then
            HLen := 1;
            Hex (1) := 48;
         else
            while V > 0 and then HLen < 16 loop
               HLen := HLen + 1;
               D := Integer (V mod 16);
               if D < 10 then
                  Hex (HLen) := D + 48;
               else
                  Hex (HLen) := (D - 10) + 97;
               end if;
               V := V / 16;
            end loop;
         end if;
         Len := Long_Integer (5 + HLen);
         Buf := Ss_Alloc_Addr (Len, 1);
         Ada_Pir_Store_U8 (Buf + 0, 116); -- t
         Ada_Pir_Store_U8 (Buf + 1, 97);  -- a
         Ada_Pir_Store_U8 (Buf + 2, 115); -- s
         Ada_Pir_Store_U8 (Buf + 3, 107); -- k
         Ada_Pir_Store_U8 (Buf + 4, 95);  -- _
         for K in 0 .. HLen - 1 loop
            Ada_Pir_Store_U8 (Buf + Long_Integer (5 + K), Hex (HLen - K));
         end loop;
      end if;
      if Out_Len /= 0 then
         Ada_Pir_Store_I64 (Out_Len, Len);
      end if;
      return Buf;
   end Task_Id_Image;

   function Task_Callable (Task_Ptr : Long_Integer) return Integer is
   begin
      if Task_Ptr = 0 then
         return 0;
      end if;
      if Atomic_Load_I32 (Task_Ptr + TCB_OFF_STATE) < 2
        and then Atomic_Load_I32 (Task_Ptr + TCB_OFF_ABNORMAL) = 0
        and then Atomic_Load_I32 (Task_Ptr + TCB_OFF_BODY_DONE) = 0
      then
         return 1;
      end if;
      return 0;
   end Task_Callable;

   function Task_Terminated (Task_Ptr : Long_Integer) return Integer is
   begin
      if Task_Ptr = 0 then
         return 1;
      end if;
      if Atomic_Load_I32 (Task_Ptr + TCB_OFF_STATE) = 2 then
         return 1;
      end if;
      return 0;
   end Task_Terminated;

   function Entry_Count (Task_Ptr : Long_Integer; Entry_Idx : Integer) return Integer is
      Mtx : Long_Integer;
      Cnt : Integer;
   begin
      if Task_Ptr = 0 then
         return 0;
      end if;
      Mtx := Ada_Pir_Load_I64 (Task_Ptr + TCB_OFF_MTX);
      Pir_Os_Mutex_Lock (Mtx);
      Cnt := Task_Queue_Count_Locked (Task_Ptr, Entry_Idx);
      Pir_Os_Mutex_Unlock (Mtx);
      return Cnt;
   end Entry_Count;

   -- =========================================================================
   -- Task Rendezvous & Selective Accept (RM 9.5.2, 9.5.3, 9.7.1, 9.7.2, 9.7.3)
   -- =========================================================================

   procedure Entry_Call (Target : Long_Integer; Entry_Idx : Integer; Params : Long_Integer) is
      Unused : Integer;
      pragma Unreferenced (Unused);
   begin
      Unused := Do_Call_Loop_Ex (0, Target, Entry_Idx, Params, 0, 0, True);
   end Entry_Call;

   function Entry_Call_Cond (Target : Long_Integer; Entry_Idx : Integer; Params : Long_Integer) return Integer is
   begin
      return Do_Call_Loop_Ex (0, Target, Entry_Idx, Params, 1, 0, True);
   end Entry_Call_Cond;

   function Entry_Call_Timed
     (Target    : Long_Integer;
      Entry_Idx : Integer;
      Params    : Long_Integer;
      Delay_Ns  : Long_Integer) return Integer is
   begin
      if Delay_Ns <= 0 then
         return Do_Call_Loop_Ex (0, Target, Entry_Idx, Params, 1, 0, True);
      end if;
      return Do_Call_Loop_Ex (0, Target, Entry_Idx, Params, 2, Pir_Os_Clock_Mono_Ns + Delay_Ns, True);
   end Entry_Call_Timed;

   function Accept_Begin (Self : Long_Integer; Entry_Idx : Integer; Params_Out : Long_Integer) return Long_Integer is
      Mtx    : constant Long_Integer := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Cv     : constant Long_Integer := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
      Node   : Long_Integer;
      Now    : Long_Integer;
      Rem_Ns : Long_Integer;
      Has_DL : Boolean;
      Min_DL : Long_Integer;
      Hit    : Boolean;
      Rc     : Integer;
      pragma Unreferenced (Rc);
   begin
      Pir_Os_Mutex_Lock (Mtx);
      loop
         Now := 0;
         if Ada_Pir_Tls_Get (TLS_ATC_TOP) /= 0 then
            Now := Pir_Os_Clock_Mono_Ns;
         end if;
         Check_Abort_Or_Atc (Self, Now, Hit, Has_DL, Min_DL);
         if Hit then
            Clear_Open_Entries (Self);
            Pir_Os_Mutex_Unlock (Mtx);
            Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
         end if;

         Node := Task_Queue_Dequeue (Self, Entry_Idx);
         if Node /= 0 then
            Clear_Open_Entries (Self);
            Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ACCEPTED);
            if Params_Out /= 0 then
               Ada_Pir_Store_I64 (Params_Out, Ada_Pir_Load_I64 (Node + CN_OFF_PARAMS));
            end if;
            Pir_Os_Mutex_Unlock (Mtx);
            return Node;
         end if;
         Clear_Open_Entries (Self);
         Set_Open_Entry (Self, Entry_Idx);
         if Has_DL then
            Rem_Ns := Min_DL - Pir_Os_Clock_Mono_Ns;
            if Rem_Ns > 0 then
               Rc := Pir_Os_Cond_Timedwait_Ns (Cv, Mtx, Rem_Ns);
            end if;
         else
            Pir_Os_Cond_Wait (Cv, Mtx);
         end if;
      end loop;
   end Accept_Begin;

   procedure Accept_End (Self : Long_Integer; Call_Ptr : Long_Integer; Raised_Exc : Long_Integer) is
      Mtx        : Long_Integer;
      Cv         : Long_Integer;
      Is_Aborted : Boolean := False;
   begin
      if Self = 0 or else Call_Ptr = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (Mtx);
      -- RM 9.5.2(25) & 9.8(15): If acceptor became abnormal during rendezvous or
      -- aborted out of accept body, propagate Tasking_Error to caller!
      if Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
         Is_Aborted := True;
      elsif Raised_Exc /= 0
        and then Ada_Pir_Load_I64 (Raised_Exc) = Ada_Pir_Exc_Tag (EXC_ABORT_SIGNAL)
      then
         Is_Aborted := True;
      end if;

      if Is_Aborted then
         Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_DONE, CALL_ABORTED);
         Notify_Node_Atc (Call_Ptr, 2);
      elsif Raised_Exc /= 0 then
         Ada_Pir_Memcpy (Call_Ptr + CN_OFF_EXC, Raised_Exc, EXC_OCC_SIZE);
         Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_DONE, CALL_DONE_EXC);
         Notify_Node_Atc (Call_Ptr, 1);
      else
         Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_DONE, CALL_DONE_OK);
         Notify_Node_Atc (Call_Ptr, 0);
      end if;
      Pir_Os_Cond_Broadcast (Cv);
      Pir_Os_Mutex_Unlock (Mtx);
   end Accept_End;

   procedure Accept_End_Requeue
     (Self, Call_Ptr : Long_Integer;
      Target_Kind    : Integer;
      Target_Handle  : Long_Integer;
      Target_Idx     : Integer;
      With_Abort     : Integer)
   is
      Mtx    : Long_Integer;
      Cv     : Long_Integer;
      Is_Atc : Boolean;
   begin
      if Self = 0 or else Call_Ptr = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (Mtx);

      -- Fast synchronous path: requeue onto the SAME task (RM 9.5.4)!
      -- Enqueues directly at tail of Target_Idx before returning so E'Count and
      -- FIFO order are immediately exact with zero race!
      if Target_Kind = 0 and then Target_Handle = Self then
         if With_Abort /= 0 and then Ada_Pir_Load_I32 (Call_Ptr + CN_OFF_CALL_MODE) = 1 then
            -- Conditional entry call requeued with abort to own task: task is executing
            -- accept so no entry is immediately open -> cancel call!
            Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_DONE, CALL_CANCELLED_COND);
         else
            Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_ABORTABLE, With_Abort);
            if With_Abort = 0 then
               Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_CALL_MODE, 0);
            end if;
            Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_DONE, CALL_QUEUED);
            Task_Queue_Enqueue (Self, Target_Idx, Call_Ptr);
         end if;
         Pir_Os_Cond_Broadcast (Cv);
         Pir_Os_Mutex_Unlock (Mtx);
         return;
      end if;

      Is_Atc := (Ada_Pir_Load_I64 (Call_Ptr + CN_OFF_ATC) /= 0);
      Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_REQ_KIND, Target_Kind);
      Ada_Pir_Store_I64 (Call_Ptr + CN_OFF_REQ_TARGET, Target_Handle);
      Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_REQ_IDX, Target_Idx);
      Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_REQ_ABORT, With_Abort);
      Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_REQ_ACK, 0);
      Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_DONE, CALL_REQUEUED);
      Pir_Os_Cond_Broadcast (Cv);

      -- Synchronous handshake for normal callers: wait until caller has enqueued on
      -- Target_Handle (or resolved immediate/conditional outcome) before returning!
      if not Is_Atc then
         while Ada_Pir_Load_I32 (Call_Ptr + CN_OFF_REQ_ACK) = 0 loop
            Pir_Os_Cond_Wait (Cv, Mtx);
         end loop;
         Pir_Os_Mutex_Unlock (Mtx);
         Free_Addr (Call_Ptr);
         return;
      end if;
      Pir_Os_Mutex_Unlock (Mtx);
   end Accept_End_Requeue;

   function Select_Wait
     (Self          : Long_Integer;
      N_Alts        : Integer;
      Alt_Kinds     : Long_Integer;
      Entry_Indices : Long_Integer;
      Delays_Ns     : Long_Integer;
      Has_Else      : Integer;
      Params_Out    : Long_Integer;
      Call_Out      : Long_Integer) return Integer
   is
      Mtx        : Long_Integer;
      Cv         : Long_Integer;
      Master     : Long_Integer;
      Open_Count : Integer := 0;
      Min_Del    : Long_Integer := -1;
      Del_Alt    : Integer := -1;
      Has_Term   : Boolean := False;
      Has_DL     : Boolean := False;
      Deadline   : Long_Integer := 0;
      K          : Integer;
      EI         : Integer;
      D          : Long_Integer;
      Node       : Long_Integer;
      Now        : Long_Integer;
      Rem_Ns     : Long_Integer;
      Wait_DL    : Long_Integer;
      Hit        : Boolean;
      Atc_Has_DL : Boolean;
      Atc_Min_DL : Long_Integer;
      Rc         : Integer;
      Need_Dec   : Boolean;
      pragma Unreferenced (Rc);
   begin
      if Self = 0 then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;
      Mtx    := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Cv     := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
      Master := Ada_Pir_Load_I64 (Self + TCB_OFF_MASTER);

      -- Inspect open alternatives once (RM 9.7.1)
      for I in 0 .. N_Alts - 1 loop
         K := Ada_Pir_Load_I32 (Alt_Kinds + Long_Integer (I) * 4);
         if K /= 0 then
            Open_Count := Open_Count + 1;
            if K = 2 then
               D := Ada_Pir_Load_I64 (Delays_Ns + Long_Integer (I) * 8);
               if Del_Alt < 0 or else D < Min_Del then
                  Min_Del := D;
                  Del_Alt := I;
               end if;
            elsif K = 3 then
               Has_Term := True;
            end if;
         end if;
      end loop;

      if Open_Count = 0 and then Has_Else = 0 then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;

      if Del_Alt >= 0 and then Min_Del > 0 then
         Has_DL   := True;
         Deadline := Pir_Os_Clock_Mono_Ns + Min_Del;
      end if;

      Pir_Os_Mutex_Lock (Mtx);
      loop
         -- Check abort / ATC first (RM 9.7.4 / 9.8, unless abort-deferred)
         Now := 0;
         if Ada_Pir_Tls_Get (TLS_ATC_TOP) /= 0 then
            Now := Pir_Os_Clock_Mono_Ns;
         end if;
         Check_Abort_Or_Atc (Self, Now, Hit, Atc_Has_DL, Atc_Min_DL);
         if Hit then
            Need_Dec := (Ada_Pir_Load_I32 (Self + TCB_OFF_AT_TERM) /= 0);
            Ada_Pir_Store_I32 (Self + TCB_OFF_AT_TERM, 0);
            Clear_Open_Entries (Self);
            Pir_Os_Mutex_Unlock (Mtx);
            if Need_Dec then
               Dec_Master_Term_Wait (Master);
            end if;
            Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
         end if;

         -- Check all open accept alternatives first
         for I in 0 .. N_Alts - 1 loop
            K := Ada_Pir_Load_I32 (Alt_Kinds + Long_Integer (I) * 4);
            if K = 1 then
               EI := Ada_Pir_Load_I32 (Entry_Indices + Long_Integer (I) * 4);
               Node := Task_Queue_Dequeue (Self, EI);
               if Node /= 0 then
                  Need_Dec := (Ada_Pir_Load_I32 (Self + TCB_OFF_AT_TERM) /= 0);
                  Ada_Pir_Store_I32 (Self + TCB_OFF_AT_TERM, 0);
                  Clear_Open_Entries (Self);
                  Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ACCEPTED);
                  if Params_Out /= 0 then
                     Ada_Pir_Store_I64 (Params_Out, Ada_Pir_Load_I64 (Node + CN_OFF_PARAMS));
                  end if;
                  if Call_Out /= 0 then
                     Ada_Pir_Store_I64 (Call_Out, Node);
                  end if;
                  Pir_Os_Mutex_Unlock (Mtx);
                  if Need_Dec then
                     Dec_Master_Term_Wait (Master);
                  end if;
                  return I;
               end if;
            end if;
         end loop;

         if Has_Else /= 0 then
            Clear_Open_Entries (Self);
            Pir_Os_Mutex_Unlock (Mtx);
            return -1;
         end if;

         -- Mark all open accept entries so Entry_Call_Cond sees them
         Clear_Open_Entries (Self);
         for I in 0 .. N_Alts - 1 loop
            if Ada_Pir_Load_I32 (Alt_Kinds + Long_Integer (I) * 4) = 1 then
               Set_Open_Entry (Self, Ada_Pir_Load_I32 (Entry_Indices + Long_Integer (I) * 4));
            end if;
         end loop;

         if Del_Alt >= 0 then
            if not Has_DL then
               Clear_Open_Entries (Self);
               Pir_Os_Mutex_Unlock (Mtx);
               return Del_Alt;
            end if;
            Now := Pir_Os_Clock_Mono_Ns;
            if Now >= Deadline then
               Clear_Open_Entries (Self);
               Pir_Os_Mutex_Unlock (Mtx);
               return Del_Alt;
            end if;
            Wait_DL := Deadline;
            if Atc_Has_DL and then Atc_Min_DL < Wait_DL then
               Wait_DL := Atc_Min_DL;
            end if;
            Rem_Ns := Wait_DL - Now;
            if Rem_Ns > 0 then
               Rc := Pir_Os_Cond_Timedwait_Ns (Cv, Mtx, Rem_Ns);
            end if;
         elsif Has_Term then
            if Ada_Pir_Load_I32 (Self + TCB_OFF_TERM_NOW) /= 0 then
               Clear_Open_Entries (Self);
               Pir_Os_Mutex_Unlock (Mtx);
               return -2;
            end if;
            if Ada_Pir_Load_I32 (Self + TCB_OFF_AT_TERM) = 0 and then Master /= 0 then
               -- Register at_terminate with Master using strict Master.Mtx -> Self.Mtx order
               Pir_Os_Mutex_Unlock (Mtx);
               declare
                  MMtx       : constant Long_Integer := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
                  MCv        : constant Long_Integer := Ada_Pir_Load_I64 (Master + MST_OFF_CV);
                  Has_Caller : Boolean := False;
               begin
                  Pir_Os_Mutex_Lock (MMtx);
                  Pir_Os_Mutex_Lock (Mtx);
                  if Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
                     Has_Caller := True;
                  else
                     for I in 0 .. N_Alts - 1 loop
                        if Ada_Pir_Load_I32 (Alt_Kinds + Long_Integer (I) * 4) = 1 then
                           EI := Ada_Pir_Load_I32 (Entry_Indices + Long_Integer (I) * 4);
                           if Task_Queue_Count_Locked (Self, EI) > 0 then
                              Has_Caller := True;
                              exit;
                           end if;
                        end if;
                     end loop;
                  end if;
                  if not Has_Caller then
                     Ada_Pir_Store_I32 (Self + TCB_OFF_AT_TERM, 1);
                     Ada_Pir_Store_I32
                       (Master + MST_OFF_TERM_WAIT,
                        Ada_Pir_Load_I32 (Master + MST_OFF_TERM_WAIT) + 1);
                  end if;
                  Pir_Os_Mutex_Unlock (Mtx);
                  if not Has_Caller then
                     Master_Check_Quiescence_Locked (Master);
                     Pir_Os_Cond_Broadcast (MCv);
                  end if;
                  Pir_Os_Mutex_Unlock (MMtx);
                  if not Has_Caller then
                     Check_Ancestor_Masters_Quiescence (Master);
                  end if;
               end;
               Pir_Os_Mutex_Lock (Mtx);
            elsif Atc_Has_DL then
               Rem_Ns := Atc_Min_DL - Pir_Os_Clock_Mono_Ns;
               if Rem_Ns > 0 then
                  Rc := Pir_Os_Cond_Timedwait_Ns (Cv, Mtx, Rem_Ns);
               end if;
            else
               Pir_Os_Cond_Wait (Cv, Mtx);
            end if;
         elsif Atc_Has_DL then
            Rem_Ns := Atc_Min_DL - Pir_Os_Clock_Mono_Ns;
            if Rem_Ns > 0 then
               Rc := Pir_Os_Cond_Timedwait_Ns (Cv, Mtx, Rem_Ns);
            end if;
         else
            Pir_Os_Cond_Wait (Cv, Mtx);
         end if;
      end loop;
   end Select_Wait;

   -- =========================================================================
   -- Cooperative ATC, Abort-Aware Delays & Thread Trampoline (RM 9.6, 9.7.4, 9.8)
   -- =========================================================================

   -- Helper worker executed by a spawned thread for entry-triggered ATC.
   -- Waits on a Call_Node pre-enqueued by Atc_Entry_Enter (ATC_OFF_PRE_NODE) or
   -- follows subsequent requeues across tasks/protected objects.
   procedure Atc_Entry_Worker (Atc : Long_Integer) is
      Wake_Mtx   : constant Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_WAKE_MTX);
      Wake_Cv    : constant Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_WAKE_CV);
      Owner_Task : constant Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_OWNER_TASK);
      Wake_Rec   : constant Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_WAKE_REC);
      Cur_Kind   : Integer := Ada_Pir_Load_I32 (Atc + ATC_OFF_TGT_KIND);
      Cur_Tgt    : Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_TARGET);
      Cur_Idx    : Integer := Ada_Pir_Load_I32 (Atc + ATC_OFF_ENTRY_IDX);
      Pkt        : constant Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_PKT);
      Pre_Node   : Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_PRE_NODE);
      Accepted   : Boolean := False;
      Done       : Boolean := False;
      Removed    : Boolean;
      Call_Tgt   : Long_Integer := 0;
      pragma Unreferenced (Removed);

      procedure Publish_Atc_Target (New_Tgt : Long_Integer) is
      begin
         Pir_Os_Mutex_Lock (Wake_Mtx);
         Ada_Pir_Store_I64 (Atc + ATC_OFF_TARGET, New_Tgt);
         Pir_Os_Mutex_Unlock (Wake_Mtx);
      end Publish_Atc_Target;

      procedure Release_Target_Ownership (Is_Prot : Boolean; Old_Tgt : Long_Integer) is
         OMtx : Long_Integer;
      begin
         -- Clear Atc.Target and drain any in-flight Atc_Cleanup_Common target broadcast
         -- BEFORE releasing target waiter ownership (strictly with Old_Tgt.Mtx unlocked).
         Pir_Os_Mutex_Lock (Wake_Mtx);
         Ada_Pir_Store_I64 (Atc + ATC_OFF_TARGET, 0);
         while Ada_Pir_Load_I32 (Atc + ATC_OFF_SIG_BUSY) > 0 loop
            Pir_Os_Cond_Wait (Wake_Cv, Wake_Mtx);
         end loop;
         Pir_Os_Mutex_Unlock (Wake_Mtx);
         if Is_Prot and then Old_Tgt /= 0 then
            OMtx := Ada_Pir_Load_I64 (Old_Tgt + PROT_OFF_MTX);
            Pir_Os_Mutex_Lock (OMtx);
            Prot_Release_Waiter_Locked (Old_Tgt);
            Pir_Os_Mutex_Unlock (OMtx);
         end if;
      end Release_Target_Ownership;

      -- Unified wait + completion/cancellation/requeue handler for both task & protected
      -- ATC Call_Nodes. Caller holds Mtx (and, if Is_Prot, holds a PROT_OFF_WAITERS ref).
      -- Always unlocks Mtx, frees Node, and releases target ownership before returning.
      procedure Wait_And_Finish_Atc_Node
        (Is_Prot       : Boolean;
         Tgt           : Long_Integer;
         Mtx           : Long_Integer;
         Cv            : Long_Integer;
         Node          : Long_Integer;
         Was_Cancelled : out Boolean)
      is
         St : Integer;
      begin
         Was_Cancelled := False;
         while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
            if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED
              and then Ada_Pir_Load_I32 (Node + CN_OFF_ABORTABLE) /= 0
              and then Atomic_Load_I32 (Atc + ATC_OFF_CANCELLED) /= 0
            then
               if Is_Prot then
                  Removed := Prot_Queue_Remove (Tgt, Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX), Node);
               else
                  Removed := Task_Queue_Remove (Tgt, Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX), Node);
               end if;
               Pir_Os_Mutex_Unlock (Mtx);
               Free_Addr (Node);
               Release_Target_Ownership (Is_Prot, Tgt);
               Was_Cancelled := True;
               return;
            end if;
            if not Is_Prot
              and then (Ada_Pir_Load_I32 (Tgt + TCB_OFF_STATE) >= 2
                        or else Atomic_Load_I32 (Tgt + TCB_OFF_BODY_DONE) /= 0)
              and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED
            then
               if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED then
                  Removed := Task_Queue_Remove (Tgt, Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX), Node);
               end if;
               Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ABORTED);
               Notify_Node_Atc (Node, 2);
               exit;
            end if;
            Pir_Os_Cond_Wait (Cv, Mtx);
         end loop;

         St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
         if St = CALL_REQUEUED then
            -- RM 9.5.4(11) / 9.7.4(7): requeue with abort remains cancellable
            Accepted := (Ada_Pir_Load_I32 (Node + CN_OFF_REQ_ABORT) = 0);
            Cur_Kind := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
            Cur_Tgt  := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
            Cur_Idx  := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
            Pir_Os_Mutex_Unlock (Mtx);
            Free_Addr (Node);
            Release_Target_Ownership (Is_Prot, Tgt);
         else
            Accepted := True;
            if St = CALL_DONE_EXC then
               Ada_Pir_Memcpy (Atc + ATC_OFF_EXC, Node + CN_OFF_EXC, EXC_OCC_SIZE);
               Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 1);
            elsif St = CALL_ABORTED then
               Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 2);
            elsif St = CALL_PROT_PROG_ERR then
               Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 3);
            end if;
            Pir_Os_Mutex_Unlock (Mtx);
            Free_Addr (Node);
            Release_Target_Ownership (Is_Prot, Tgt);
            Done := True;
         end if;
      end Wait_And_Finish_Atc_Node;
   begin
      Ada_Pir_Store_I64 (Atc + ATC_OFF_PRE_NODE, 0);

      while not Done loop
         if Pre_Node /= 0 then
            declare
               Node          : constant Long_Integer := Pre_Node;
               Is_Prot       : constant Boolean      := (Cur_Kind /= 0);
               Mtx           : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt);
               Cv            : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + 8);
               Was_Cancelled : Boolean;
            begin
               Pre_Node := 0;
               Pir_Os_Mutex_Lock (Mtx);
               Wait_And_Finish_Atc_Node (Is_Prot, Cur_Tgt, Mtx, Cv, Node, Was_Cancelled);
               if Was_Cancelled then
                  return;
               end if;
            end;
         elsif Cur_Tgt = 0 then
            if Cur_Kind = 0 then
               Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 2);
            else
               Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 3);
            end if;
            Done := True;
            exit;
         elsif Cur_Kind = 0 then
            declare
               TMtx          : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + TCB_OFF_MTX);
               TCv           : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + TCB_OFF_CV);
               Node          : Long_Integer;
               Was_Cancelled : Boolean;
            begin
               Pir_Os_Mutex_Lock (TMtx);
               if not Accepted and then Atomic_Load_I32 (Atc + ATC_OFF_CANCELLED) /= 0 then
                  Pir_Os_Mutex_Unlock (TMtx);
                  Release_Target_Ownership (False, 0);
                  return;
               end if;
               if Ada_Pir_Load_I32 (Cur_Tgt + TCB_OFF_STATE) >= 2
                 or else Atomic_Load_I32 (Cur_Tgt + TCB_OFF_ABNORMAL) /= 0
                 or else Atomic_Load_I32 (Cur_Tgt + TCB_OFF_BODY_DONE) /= 0
               then
                  Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 2);
                  Pir_Os_Mutex_Unlock (TMtx);
                  Done := True;
                  exit;
               end if;

               Node := Alloc_Call_Node (Pkt);
               Ada_Pir_Store_I64 (Node + CN_OFF_ATC, Atc);
               if Accepted then
                  Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 0);
               else
                  Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 1);
               end if;
               Task_Queue_Enqueue (Cur_Tgt, Cur_Idx, Node);
               Pir_Os_Cond_Broadcast (TCv);
               Publish_Atc_Target (Cur_Tgt);

               Wait_And_Finish_Atc_Node (False, Cur_Tgt, TMtx, TCv, Node, Was_Cancelled);
               if Was_Cancelled then
                  return;
               end if;
            end;
         else
            declare
               PMtx          : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_MTX);
               PCv           : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_CV);
               Obj           : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_OBJ);
               BTbl          : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_BTBL);
               BodyT         : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_BODYT);
               BFn           : Long_Integer;
               EFn           : Long_Integer;
               Exc_B         : Long_Integer;
               Node          : Long_Integer;
               BR            : Integer;
               Rc            : Integer;
               Bar_Exc       : Boolean;
               Do_Queue      : Boolean := False;
               Q_Idx         : Integer := Cur_Idx;
               Was_Cancelled : Boolean;
            begin
               Pir_Os_Mutex_Lock (PMtx);
               if not Accepted and then Atomic_Load_I32 (Atc + ATC_OFF_CANCELLED) /= 0 then
                  Pir_Os_Mutex_Unlock (PMtx);
                  Release_Target_Ownership (False, 0);
                  return;
               end if;
               if Ada_Pir_Load_I32 (Cur_Tgt + PROT_OFF_FINALIZED) /= 0 then
                  Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 3);
                  Pir_Os_Mutex_Unlock (PMtx);
                  Done := True;
                  exit;
               end if;

               BR := 0;
               if Prot_Queue_Count_Locked (Cur_Tgt, Cur_Idx) = 0 then
                  BFn := Ada_Pir_Load_I64 (BTbl + Long_Integer (Cur_Idx) * 8);
                  BR  := Eval_Prot_Barrier_Locked (BFn, Obj, Cur_Idx);
                  if BR = 2 then
                     Fail_All_Prot_Queues_Locked (Cur_Tgt);
                     Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 3);
                     Pir_Os_Mutex_Unlock (PMtx);
                     Done := True;
                     exit;
                  end if;
               end if;

               if BR /= 0 then
                  Accepted := True;
                  Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                  EFn := Ada_Pir_Load_I64 (BodyT + Long_Integer (Cur_Idx) * 8);
                  Rc := 0;
                  Exc_B := Alloc_Addr (EXC_OCC_SIZE);
                  if EFn /= 0 then
                     Defer_Abort_Push;
                     Rc := Ada_Pir_Call_Prot_Entry_Idx (EFn, Obj, Pkt, Cur_Idx, Exc_B);
                     Defer_Abort_Pop;
                  end if;
                  if Rc /= 0 then
                     Ada_Pir_Memcpy (Atc + ATC_OFF_EXC, Exc_B, EXC_OCC_SIZE);
                     Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 1);
                     Free_Addr (Exc_B);
                     Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                     Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                     if Bar_Exc then
                        Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 3);
                     end if;
                     Pir_Os_Mutex_Unlock (PMtx);
                     Done := True;
                  else
                     Free_Addr (Exc_B);
                     if Ada_Pir_Tls_Get (TLS_REQ_ACTIVE) /= 0 then
                        declare
                           T_Kind : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_KIND));
                           T_Tgt  : constant Long_Integer := Ada_Pir_Tls_Get (TLS_REQ_TARGET);
                           T_Idx  : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_IDX));
                           T_Abt  : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_ABORT));
                        begin
                           Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                           -- RM 9.5.4(11) / 9.7.4(7): requeue with abort remains cancellable
                           Accepted := (T_Abt = 0);
                           if T_Kind = 1 and then T_Tgt = Cur_Tgt then
                              Do_Queue := True;
                              Q_Idx    := T_Idx;
                           else
                              Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                              Pir_Os_Mutex_Unlock (PMtx);
                              if Bar_Exc then
                                 Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 3);
                                 Done := True;
                              else
                                 Cur_Kind := T_Kind;
                                 Cur_Tgt  := T_Tgt;
                                 Cur_Idx  := T_Idx;
                              end if;
                           end if;
                        end;
                     else
                        Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                        if Bar_Exc then
                           Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 3);
                        end if;
                        Pir_Os_Mutex_Unlock (PMtx);
                        Done := True;
                     end if;
                  end if;
               else
                  Do_Queue := True;
                  Q_Idx    := Cur_Idx;
               end if;

               if Do_Queue then
                  Node := Alloc_Call_Node (Pkt);
                  Ada_Pir_Store_I64 (Node + CN_OFF_ATC, Atc);
                  if Accepted then
                     Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 0);
                  else
                     Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 1);
                  end if;
                  Prot_Queue_Enqueue (Cur_Tgt, Q_Idx, Node);
                  Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                  -- RM 9.5.3(7): Do not drop a barrier exception raised after this node completed
                  if Bar_Exc and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_DONE_OK then
                     Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_PROT_PROG_ERR);
                     Ada_Pir_Store_I32 (Atc + ATC_OFF_EXC_KIND, 3);
                  end if;
                  Ada_Pir_Store_I32
                    (Cur_Tgt + PROT_OFF_WAITERS,
                     Ada_Pir_Load_I32 (Cur_Tgt + PROT_OFF_WAITERS) + 1);
                  Publish_Atc_Target (Cur_Tgt);

                  Wait_And_Finish_Atc_Node (True, Cur_Tgt, PMtx, PCv, Node, Was_Cancelled);
                  if Was_Cancelled then
                     return;
                  end if;
               end if;
            end;
         end if;
      end loop;

      -- Triggered! Wake owner thread immediately (and any blocked entry call target CV).
      Pir_Os_Mutex_Lock (Wake_Mtx);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_TARGET, 0);
      Atomic_Store_I32 (Atc + ATC_OFF_QUEUED, 1);
      Atomic_Store_I32 (Atc + ATC_OFF_TRIGGERED, 1);
      Pir_Os_Cond_Broadcast (Wake_Cv);
      if Owner_Task /= 0 then
         Call_Tgt := Ada_Pir_Load_I64 (Owner_Task + TCB_OFF_CUR_CALL_TGT);
         if Call_Tgt /= 0 then
            Ada_Pir_Store_I32
              (Owner_Task + TCB_OFF_SIG_BUSY,
               Ada_Pir_Load_I32 (Owner_Task + TCB_OFF_SIG_BUSY) + 1);
         end if;
      elsif Wake_Rec /= 0 then
         Call_Tgt := Ada_Pir_Load_I64 (Wake_Rec + MW_OFF_TGT);
         if Call_Tgt /= 0 then
            Ada_Pir_Store_I32
              (Wake_Rec + MW_OFF_SIG_BUSY,
               Ada_Pir_Load_I32 (Wake_Rec + MW_OFF_SIG_BUSY) + 1);
         end if;
      end if;
      Pir_Os_Mutex_Unlock (Wake_Mtx);

      if Call_Tgt /= 0 then
         declare
            CMtx : constant Long_Integer := Ada_Pir_Load_I64 (Call_Tgt);
            CCv  : constant Long_Integer := Ada_Pir_Load_I64 (Call_Tgt + 8);
         begin
            Pir_Os_Mutex_Lock (CMtx);
            Pir_Os_Cond_Broadcast (CCv);
            Pir_Os_Mutex_Unlock (CMtx);
         end;
         Pir_Os_Mutex_Lock (Wake_Mtx);
         if Owner_Task /= 0 then
            Ada_Pir_Store_I32
              (Owner_Task + TCB_OFF_SIG_BUSY,
               Ada_Pir_Load_I32 (Owner_Task + TCB_OFF_SIG_BUSY) - 1);
         else
            Ada_Pir_Store_I32
              (Wake_Rec + MW_OFF_SIG_BUSY,
               Ada_Pir_Load_I32 (Wake_Rec + MW_OFF_SIG_BUSY) - 1);
         end if;
         Pir_Os_Cond_Broadcast (Wake_Cv);
         Pir_Os_Mutex_Unlock (Wake_Mtx);
      end if;
   end Atc_Entry_Worker;

   procedure Task_Trampoline (Arg : Long_Integer);
   pragma Export (C, Task_Trampoline, "__ada95_task_trampoline");

   procedure Task_Trampoline (Arg : Long_Integer) is
      Fn        : constant Long_Integer := Ada_Pir_Load_I64 (Arg + TCB_OFF_BODY_FN);
      Env       : constant Long_Integer := Ada_Pir_Load_I64 (Arg + TCB_OFF_ENV);
      Guard_Tok : Long_Integer;
   begin
      if Fn = 0 and then Env = ATC_MAGIC then
         Atc_Entry_Worker (Arg);
         return;
      end if;
      Guard_Tok := Pir_Os_Stack_Guard_Install;
      Ada_Pir_Tls_Set (TLS_CURRENT_TASK, Arg);
      begin
         Ada_Pir_Call_Task_Body (Fn, Env, Arg);
      exception
         when others =>
            null;
      end;
      Task_Completed (Arg);
      Pir_Os_Stack_Guard_Uninstall (Guard_Tok);
   end Task_Trampoline;

   procedure Atc_Check is
      Self   : constant Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      Now    : Long_Integer := 0;
      Hit    : Boolean;
      Has_DL : Boolean;
      Min_DL : Long_Integer;
      pragma Unreferenced (Has_DL, Min_DL);
   begin
      if Ada_Pir_Tls_Get (TLS_ABORT_DEFER) > 0 then
         return;
      end if;
      if Ada_Pir_Tls_Get (TLS_ATC_TOP) /= 0 then
         Now := Pir_Os_Clock_Mono_Ns;
      end if;
      Check_Abort_Or_Atc (Self, Now, Hit, Has_DL, Min_DL);
      if Hit then
         Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
      end if;
   end Atc_Check;

   procedure Delay_Wait_Mono (Deadline_Ns : Long_Integer) is
      Self     : constant Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      Wake_Rec : constant Long_Integer := Get_Thread_Wake_Rec;
      Mtx      : constant Long_Integer := Ada_Pir_Load_I64 (Wake_Rec);
      Cv       : constant Long_Integer := Ada_Pir_Load_I64 (Wake_Rec + 8);
      Now      : Long_Integer;
      Target   : Long_Integer;
      Hit      : Boolean;
      Has_DL   : Boolean;
      Min_DL   : Long_Integer;
      Rc       : Integer;
      pragma Unreferenced (Rc);
   begin
      Pir_Os_Mutex_Lock (Mtx);
      loop
         Now := Pir_Os_Clock_Mono_Ns;
         Check_Abort_Or_Atc (Self, Now, Hit, Has_DL, Min_DL);
         if Hit then
            Pir_Os_Mutex_Unlock (Mtx);
            Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
         end if;

         if Now >= Deadline_Ns then
            Pir_Os_Mutex_Unlock (Mtx);
            return;
         end if;

         Target := Deadline_Ns;
         if Has_DL and then Min_DL < Target then
            Target := Min_DL;
         end if;

         Rc := Pir_Os_Cond_Timedwait_Ns (Cv, Mtx, Target - Now);
      end loop;
   end Delay_Wait_Mono;

   procedure Delay_Rel_Ns (Dur_Ns : Long_Integer) is
   begin
      Atc_Check;
      if Dur_Ns > 0 then
         Delay_Wait_Mono (Pir_Os_Clock_Mono_Ns + Dur_Ns);
      end if;
   end Delay_Rel_Ns;

   procedure Delay_Until_Wall_Ns (Abs_Ns : Long_Integer) is
      Diff : Long_Integer;
   begin
      Atc_Check;
      Diff := Abs_Ns - Clock_Ns;
      if Diff > 0 then
         Delay_Wait_Mono (Pir_Os_Clock_Mono_Ns + Diff);
      end if;
   end Delay_Until_Wall_Ns;

   procedure Delay_Until_Mono_Ns (Abs_Ns : Long_Integer) is
   begin
      Atc_Check;
      if Abs_Ns > Mono_Clock_Ns then
         Delay_Wait_Mono (Abs_Ns);
      end if;
   end Delay_Until_Mono_Ns;

   function Alloc_Atc_Frame (Wake_Rec : Long_Integer; Kind : Integer) return Long_Integer is
      Atc : constant Long_Integer := Alloc_Addr (ATC_SIZE);
   begin
      Ada_Pir_Memset (Atc, 0, ATC_SIZE);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_WAKE_MTX,   Ada_Pir_Load_I64 (Wake_Rec));
      Ada_Pir_Store_I64 (Atc + ATC_OFF_WAKE_CV,    Ada_Pir_Load_I64 (Wake_Rec + 8));
      Ada_Pir_Store_I64 (Atc + ATC_OFF_ZERO_FN,    0);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_MAGIC,      ATC_MAGIC);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_PREV,       Ada_Pir_Tls_Get (TLS_ATC_TOP));
      Ada_Pir_Store_I32 (Atc + ATC_OFF_KIND,       Kind);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_OWNER_TASK, Ada_Pir_Tls_Get (TLS_CURRENT_TASK));
      Ada_Pir_Store_I64 (Atc + ATC_OFF_WAKE_REC,   Wake_Rec);
      return Atc;
   end Alloc_Atc_Frame;

   function Atc_Delay_Enter (Dur_Ns : Long_Integer) return Long_Integer is
      Wake_Rec : constant Long_Integer := Get_Thread_Wake_Rec;
      Atc      : constant Long_Integer := Alloc_Atc_Frame (Wake_Rec, 0);
      Now      : constant Long_Integer := Pir_Os_Clock_Mono_Ns;
   begin
      if Dur_Ns <= 0 then
         Ada_Pir_Store_I64 (Atc + ATC_OFF_DEADLINE, Now);
         Atomic_Store_I32 (Atc + ATC_OFF_TRIGGERED, 1);
      else
         Ada_Pir_Store_I64 (Atc + ATC_OFF_DEADLINE, Now + Dur_Ns);
         Atomic_Store_I32 (Atc + ATC_OFF_TRIGGERED, 0);
      end if;
      Ada_Pir_Atc_Active_Delta (1);
      Ada_Pir_Tls_Set (TLS_ATC_TOP, Atc);
      return Atc;
   end Atc_Delay_Enter;

   function Atc_Entry_Enter
     (Target_Kind : Integer;
      Target      : Long_Integer;
      Entry_Idx   : Integer;
      Pkt         : Long_Integer) return Long_Integer
   is
      Wake_Rec : constant Long_Integer := Get_Thread_Wake_Rec;
      Cur_Kind : Integer := Target_Kind;
      Cur_Tgt  : Long_Integer := Target;
      Cur_Idx  : Integer := Entry_Idx;
      Ack_Mtx  : Long_Integer := 0;
      Ack_Cv   : Long_Integer := 0;
      Ack_Node : Long_Integer := 0;
      Unused   : Integer;
      pragma Unreferenced (Unused);

      procedure Send_Req_Ack is
      begin
         if Ack_Node /= 0 then
            Pir_Os_Mutex_Lock (Ack_Mtx);
            Ada_Pir_Store_I32 (Ack_Node + CN_OFF_REQ_ACK, 1);
            Pir_Os_Cond_Broadcast (Ack_Cv);
            Pir_Os_Mutex_Unlock (Ack_Mtx);
            Ack_Mtx  := 0;
            Ack_Cv   := 0;
            Ack_Node := 0;
         end if;
      end Send_Req_Ack;

      function Prep_Queued_Atc (Kind : Integer; Tgt : Long_Integer; Idx : Integer) return Long_Integer is
         A : constant Long_Integer := Alloc_Atc_Frame (Wake_Rec, 1);
      begin
         Ada_Pir_Store_I32 (A + ATC_OFF_TGT_KIND,  Kind);
         Ada_Pir_Store_I64 (A + ATC_OFF_TARGET,    Tgt);
         Ada_Pir_Store_I32 (A + ATC_OFF_ENTRY_IDX, Idx);
         Ada_Pir_Store_I64 (A + ATC_OFF_PKT,       Pkt);
         Atomic_Store_I32  (A + ATC_OFF_QUEUED,    1);
         return A;
      end Prep_Queued_Atc;

      function Launch_Queued_Atc (Atc : Long_Integer) return Long_Integer is
         Thr : Long_Integer;
      begin
         Ada_Pir_Atc_Active_Delta (1);
         Ada_Pir_Tls_Set (TLS_ATC_TOP, Atc);
         Thr := Pir_Os_Thread_Spawn (Ada_Pir_Task_Trampoline_Addr, Atc, 0, 0);
         Ada_Pir_Store_I64 (Atc + ATC_OFF_THREAD, Thr);
         return Atc;
      end Launch_Queued_Atc;
   begin
      Atc_Check;
      loop
         if Cur_Tgt = 0 then
            Send_Req_Ack;
            if Cur_Kind = 0 then
               Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
            else
               Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
            end if;
         end if;

         if Cur_Kind = 0 then
            -- Task triggering entry call: single-lock probe -> sync fast-path or zero-race async queue
            declare
               TMtx    : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + TCB_OFF_MTX);
               TCv     : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + TCB_OFF_CV);
               Atc     : Long_Integer;
               Node    : Long_Integer;
               St      : Integer;
               Removed : Boolean;
               pragma Unreferenced (Removed);
            begin
               Pir_Os_Mutex_Lock (TMtx);
               if Ada_Pir_Load_I32 (Cur_Tgt + TCB_OFF_STATE) >= 2
                 or else Atomic_Load_I32 (Cur_Tgt + TCB_OFF_ABNORMAL) /= 0
                 or else Atomic_Load_I32 (Cur_Tgt + TCB_OFF_BODY_DONE) /= 0
               then
                  Pir_Os_Mutex_Unlock (TMtx);
                  Send_Req_Ack;
                  Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
               end if;

               if Is_Entry_Open (Cur_Tgt, Cur_Idx)
                 and then Task_Queue_Count_Locked (Cur_Tgt, Cur_Idx) = 0
               then
                  -- Synchronous fast-path (RM 9.7.4(6)): immediately accepted by task
                  Clear_Open_Entries (Cur_Tgt);
                  Node := Alloc_Call_Node (Pkt);
                  Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 0);
                  Task_Queue_Enqueue (Cur_Tgt, Cur_Idx, Node);
                  Pir_Os_Cond_Broadcast (TCv);

                  if Ack_Node /= 0 then
                     Pir_Os_Mutex_Unlock (TMtx);
                     Send_Req_Ack;
                     Pir_Os_Mutex_Lock (TMtx);
                  end if;

                  while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
                     if (Ada_Pir_Load_I32 (Cur_Tgt + TCB_OFF_STATE) >= 2
                         or else Atomic_Load_I32 (Cur_Tgt + TCB_OFF_BODY_DONE) /= 0)
                       and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED
                     then
                        if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED then
                           Removed := Task_Queue_Remove (Cur_Tgt, Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX), Node);
                        end if;
                        Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ABORTED);
                        exit;
                     end if;
                     Pir_Os_Cond_Wait (TCv, TMtx);
                  end loop;

                  St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
                  if St = CALL_REQUEUED then
                     declare
                        T_Kind : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
                        T_Tgt  : constant Long_Integer := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
                        T_Idx  : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
                        T_Abt  : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_ABORT);
                     begin
                        Ack_Mtx  := TMtx;
                        Ack_Cv   := TCv;
                        Ack_Node := Node;
                        Pir_Os_Mutex_Unlock (TMtx);
                        if T_Abt = 0 then
                           -- RM 9.5.4(11) / 9.7.4(6): requeue without abort completes synchronously
                           Send_Req_Ack;
                           Unused := Do_Call_Loop_Ex (T_Kind, T_Tgt, T_Idx, Pkt, 0, 0, False);
                           return 0;
                        end if;
                        Cur_Kind := T_Kind;
                        Cur_Tgt  := T_Tgt;
                        Cur_Idx  := T_Idx;
                     end;
                  elsif St = CALL_DONE_EXC then
                     declare
                        Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
                     begin
                        Ada_Pir_Memcpy (Scratch, Node + CN_OFF_EXC, EXC_OCC_SIZE);
                        Pir_Os_Mutex_Unlock (TMtx);
                        Free_Addr (Node);
                        Ada_Pir_Raise_Occ (Scratch);
                     end;
                  elsif St = CALL_ABORTED then
                     Pir_Os_Mutex_Unlock (TMtx);
                     Free_Addr (Node);
                     Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
                  else
                     Pir_Os_Mutex_Unlock (TMtx);
                     Free_Addr (Node);
                     Atc_Check;
                     return 0;
                  end if;
               else
                  -- Must queue: allocate ATC + enqueue Call_Node under the SAME lock (zero race!)
                  Atc  := Prep_Queued_Atc (0, Cur_Tgt, Cur_Idx);
                  Node := Alloc_Call_Node (Pkt);
                  Ada_Pir_Store_I64 (Node + CN_OFF_ATC, Atc);
                  Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 1);
                  Ada_Pir_Store_I64 (Atc + ATC_OFF_PRE_NODE, Node);
                  Task_Queue_Enqueue (Cur_Tgt, Cur_Idx, Node);
                  Pir_Os_Cond_Broadcast (TCv);
                  Pir_Os_Mutex_Unlock (TMtx);
                  Send_Req_Ack;
                  return Launch_Queued_Atc (Atc);
               end if;
            end;
         else
            -- Protected triggering entry call: single-lock barrier check -> sync fast-path or async queue
            declare
               PMtx         : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_MTX);
               PCv          : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_CV);
               Obj          : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_OBJ);
               BTbl         : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_BTBL);
               BodyT        : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_BODYT);
               BFn          : Long_Integer;
               EFn          : Long_Integer;
               Exc_B        : Long_Integer;
               Atc          : Long_Integer;
               Node         : Long_Integer;
               BR           : Integer;
               Rc           : Integer;
               St           : Integer;
               Bar_Exc      : Boolean;
               Do_Queue_Asy : Boolean := False;
               Do_Sync_Wait : Boolean := False;
               Q_Idx        : Integer := Cur_Idx;
            begin
               Pir_Os_Mutex_Lock (PMtx);
               if Ada_Pir_Load_I32 (Cur_Tgt + PROT_OFF_FINALIZED) /= 0 then
                  Pir_Os_Mutex_Unlock (PMtx);
                  Send_Req_Ack;
                  Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
               end if;

               BR := 0;
               if Prot_Queue_Count_Locked (Cur_Tgt, Cur_Idx) = 0 then
                  BFn := Ada_Pir_Load_I64 (BTbl + Long_Integer (Cur_Idx) * 8);
                  BR  := Eval_Prot_Barrier_Locked (BFn, Obj, Cur_Idx);
                  if BR = 2 then
                     Fail_All_Prot_Queues_Locked (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (PMtx);
                     Send_Req_Ack;
                     Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                  end if;
               end if;

               if BR /= 0 then
                  -- Synchronous fast-path (RM 9.7.4(6)): execute entry body directly
                  Send_Req_Ack;
                  Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                  EFn := Ada_Pir_Load_I64 (BodyT + Long_Integer (Cur_Idx) * 8);
                  Rc := 0;
                  Exc_B := Alloc_Addr (EXC_OCC_SIZE);
                  if EFn /= 0 then
                     Defer_Abort_Push;
                     Rc := Ada_Pir_Call_Prot_Entry_Idx (EFn, Obj, Pkt, Cur_Idx, Exc_B);
                     Defer_Abort_Pop;
                  end if;
                  if Rc /= 0 then
                     Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                     Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (PMtx);
                     if Bar_Exc then
                        Free_Addr (Exc_B);
                        Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                     end if;
                     declare
                        Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
                     begin
                        Ada_Pir_Memcpy (Scratch, Exc_B, EXC_OCC_SIZE);
                        Free_Addr (Exc_B);
                        Ada_Pir_Raise_Occ (Scratch);
                     end;
                  end if;
                  Free_Addr (Exc_B);
                  if Ada_Pir_Tls_Get (TLS_REQ_ACTIVE) /= 0 then
                     declare
                        T_Kind : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_KIND));
                        T_Tgt  : constant Long_Integer := Ada_Pir_Tls_Get (TLS_REQ_TARGET);
                        T_Idx  : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_IDX));
                        T_Abt  : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_ABORT));
                     begin
                        Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                        if T_Kind = 1 and then T_Tgt = Cur_Tgt then
                           Q_Idx := T_Idx;
                           if T_Abt /= 0 then
                              Do_Queue_Asy := True;
                           else
                              Do_Sync_Wait := True;
                           end if;
                        else
                           Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                           Pir_Os_Mutex_Unlock (PMtx);
                           if Bar_Exc then
                              Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                           end if;
                           if T_Abt = 0 then
                              Unused := Do_Call_Loop_Ex (T_Kind, T_Tgt, T_Idx, Pkt, 0, 0, False);
                              return 0;
                           end if;
                           Cur_Kind := T_Kind;
                           Cur_Tgt  := T_Tgt;
                           Cur_Idx  := T_Idx;
                        end if;
                     end;
                  else
                     Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (PMtx);
                     if Bar_Exc then
                        Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                     end if;
                     Atc_Check;
                     return 0;
                  end if;
               else
                  Do_Queue_Asy := True;
                  Q_Idx        := Cur_Idx;
               end if;

               if Do_Sync_Wait then
                  -- Internal requeue WITHOUT abort: wait synchronously to completion
                  Node := Alloc_Call_Node (Pkt);
                  Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 0);
                  Prot_Queue_Enqueue (Cur_Tgt, Q_Idx, Node);
                  Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                  if Bar_Exc and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_DONE_OK then
                     Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_PROT_PROG_ERR);
                  end if;
                  Ada_Pir_Store_I32
                    (Cur_Tgt + PROT_OFF_WAITERS,
                     Ada_Pir_Load_I32 (Cur_Tgt + PROT_OFF_WAITERS) + 1);
                  while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
                     Pir_Os_Cond_Wait (PCv, PMtx);
                  end loop;
                  Prot_Release_Waiter_Locked (Cur_Tgt);
                  St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
                  if St = CALL_REQUEUED then
                     declare
                        T_Kind : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
                        T_Tgt  : constant Long_Integer := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
                        T_Idx  : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
                        T_Abt  : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_ABORT);
                     begin
                        Pir_Os_Mutex_Unlock (PMtx);
                        Free_Addr (Node);
                        if T_Abt = 0 then
                           Unused := Do_Call_Loop_Ex (T_Kind, T_Tgt, T_Idx, Pkt, 0, 0, False);
                           return 0;
                        end if;
                        Cur_Kind := T_Kind;
                        Cur_Tgt  := T_Tgt;
                        Cur_Idx  := T_Idx;
                     end;
                  elsif St = CALL_DONE_EXC then
                     declare
                        Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
                     begin
                        Ada_Pir_Memcpy (Scratch, Node + CN_OFF_EXC, EXC_OCC_SIZE);
                        Pir_Os_Mutex_Unlock (PMtx);
                        Free_Addr (Node);
                        Ada_Pir_Raise_Occ (Scratch);
                     end;
                  elsif St = CALL_PROT_PROG_ERR then
                     Pir_Os_Mutex_Unlock (PMtx);
                     Free_Addr (Node);
                     Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                  else
                     Pir_Os_Mutex_Unlock (PMtx);
                     Free_Addr (Node);
                     Atc_Check;
                     return 0;
                  end if;
               elsif Do_Queue_Asy then
                  -- Enqueue Call_Node under the SAME PO lock, then re-evaluate barriers (E'Count / internal requeue)
                  Atc  := Prep_Queued_Atc (1, Cur_Tgt, Q_Idx);
                  Node := Alloc_Call_Node (Pkt);
                  Ada_Pir_Store_I64 (Node + CN_OFF_ATC, Atc);
                  Ada_Pir_Store_I32 (Node + CN_OFF_ABORTABLE, 1);
                  Ada_Pir_Store_I64 (Atc + ATC_OFF_PRE_NODE, Node);
                  Prot_Queue_Enqueue (Cur_Tgt, Q_Idx, Node);
                  Send_Req_Ack;
                  Bar_Exc := Service_Prot_Queues (Cur_Tgt);
                  if Bar_Exc and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_DONE_OK then
                     Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_PROT_PROG_ERR);
                  end if;

                  St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
                  if St <= CALL_ACCEPTED and then Ada_Pir_Load_I32 (Node + CN_OFF_ABORTABLE) = 0 then
                     -- Internal requeue without abort occurred during Service_Prot_Queues: wait synchronously!
                     Ada_Pir_Store_I64 (Node + CN_OFF_ATC, 0);
                     Free_Addr (Atc);
                     Ada_Pir_Store_I32
                       (Cur_Tgt + PROT_OFF_WAITERS,
                        Ada_Pir_Load_I32 (Cur_Tgt + PROT_OFF_WAITERS) + 1);
                     while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
                        Pir_Os_Cond_Wait (PCv, PMtx);
                     end loop;
                     Prot_Release_Waiter_Locked (Cur_Tgt);
                     St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
                     Atc := 0;
                  end if;

                  if St > CALL_ACCEPTED then
                     -- Completed or externally requeued synchronously without needing a worker thread
                     if Atc /= 0 then
                        Free_Addr (Atc);
                     end if;
                     if St = CALL_REQUEUED then
                        declare
                           T_Kind : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
                           T_Tgt  : constant Long_Integer := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
                           T_Idx  : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
                           T_Abt  : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_ABORT);
                        begin
                           Pir_Os_Mutex_Unlock (PMtx);
                           Free_Addr (Node);
                           if T_Abt = 0 then
                              Unused := Do_Call_Loop_Ex (T_Kind, T_Tgt, T_Idx, Pkt, 0, 0, False);
                              return 0;
                           end if;
                           Cur_Kind := T_Kind;
                           Cur_Tgt  := T_Tgt;
                           Cur_Idx  := T_Idx;
                        end;
                     elsif St = CALL_DONE_EXC then
                        declare
                           Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
                        begin
                           Ada_Pir_Memcpy (Scratch, Node + CN_OFF_EXC, EXC_OCC_SIZE);
                           Pir_Os_Mutex_Unlock (PMtx);
                           Free_Addr (Node);
                           Ada_Pir_Raise_Occ (Scratch);
                        end;
                     elsif St = CALL_PROT_PROG_ERR then
                        Pir_Os_Mutex_Unlock (PMtx);
                        Free_Addr (Node);
                        Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
                     else
                        Pir_Os_Mutex_Unlock (PMtx);
                        Free_Addr (Node);
                        Atc_Check;
                        return 0;
                     end if;
                  else
                     -- Genuinely queued & abortable: transfer waiter ref to Atc_Entry_Worker
                     Ada_Pir_Store_I32
                       (Cur_Tgt + PROT_OFF_WAITERS,
                        Ada_Pir_Load_I32 (Cur_Tgt + PROT_OFF_WAITERS) + 1);
                     Pir_Os_Mutex_Unlock (PMtx);
                     return Launch_Queued_Atc (Atc);
                  end if;
               end if;
            end;
         end if;
      end loop;
   end Atc_Entry_Enter;

   procedure Atc_Cleanup_Common (Atc : Long_Integer; Trig : out Integer; Exc_K : out Integer) is
      Prev     : Long_Integer;
      Kind     : Integer;
      Wake_Mtx : Long_Integer;
      Wake_Cv  : Long_Integer;
      Tgt      : Long_Integer := 0;
      Thr      : Long_Integer;
      Rc       : Integer;
      pragma Unreferenced (Rc);
   begin
      Prev := Ada_Pir_Load_I64 (Atc + ATC_OFF_PREV);
      Ada_Pir_Tls_Set (TLS_ATC_TOP, Prev);
      Ada_Pir_Atc_Active_Delta (-1);

      Kind := Ada_Pir_Load_I32 (Atc + ATC_OFF_KIND);
      if Kind = 1 then
         Atomic_Store_I32 (Atc + ATC_OFF_CANCELLED, 1);
         if Atomic_Load_I32 (Atc + ATC_OFF_TRIGGERED) = 0 then
            Wake_Mtx := Ada_Pir_Load_I64 (Atc + ATC_OFF_WAKE_MTX);
            Wake_Cv  := Ada_Pir_Load_I64 (Atc + ATC_OFF_WAKE_CV);
            Pir_Os_Mutex_Lock (Wake_Mtx);
            if Atomic_Load_I32 (Atc + ATC_OFF_TRIGGERED) = 0 then
               Tgt := Ada_Pir_Load_I64 (Atc + ATC_OFF_TARGET);
               if Tgt /= 0 then
                  -- Pin target lifetime via ATC_OFF_SIG_BUSY until broadcast finishes
                  Ada_Pir_Store_I32
                    (Atc + ATC_OFF_SIG_BUSY,
                     Ada_Pir_Load_I32 (Atc + ATC_OFF_SIG_BUSY) + 1);
               end if;
            end if;
            Pir_Os_Mutex_Unlock (Wake_Mtx);
            if Tgt /= 0 then
               -- Both Task TCB and Protected Header store mtx at off 0 and cv at off 8
               declare
                  TMtx : constant Long_Integer := Ada_Pir_Load_I64 (Tgt);
                  TCv  : constant Long_Integer := Ada_Pir_Load_I64 (Tgt + 8);
               begin
                  Pir_Os_Mutex_Lock (TMtx);
                  Pir_Os_Cond_Broadcast (TCv);
                  Pir_Os_Mutex_Unlock (TMtx);
               end;
               Pir_Os_Mutex_Lock (Wake_Mtx);
               Ada_Pir_Store_I32
                 (Atc + ATC_OFF_SIG_BUSY,
                  Ada_Pir_Load_I32 (Atc + ATC_OFF_SIG_BUSY) - 1);
               Pir_Os_Cond_Broadcast (Wake_Cv);
               Pir_Os_Mutex_Unlock (Wake_Mtx);
            end if;
         end if;
         Thr := Ada_Pir_Load_I64 (Atc + ATC_OFF_THREAD);
         if Thr /= 0 then
            Rc := Pir_Os_Thread_Join (Thr);
         end if;
      end if;

      Trig  := Atomic_Load_I32 (Atc + ATC_OFF_TRIGGERED);
      Exc_K := Ada_Pir_Load_I32 (Atc + ATC_OFF_EXC_KIND);
   end Atc_Cleanup_Common;

   -- Cancel ATC frame without propagating trigger exceptions (used when another exception
   -- already escaped from the abortable part).
   procedure Atc_Cancel (Atc : Long_Integer);
   pragma Export (C, Atc_Cancel, "__ada_atc_cancel");

   procedure Atc_Cancel (Atc : Long_Integer) is
      Trig  : Integer;
      Exc_K : Integer;
      pragma Warnings (Off, Trig);
      pragma Warnings (Off, Exc_K);
   begin
      if Atc = 0 then
         return;
      end if;
      Atc_Cleanup_Common (Atc, Trig, Exc_K);
      Free_Addr (Atc);
   end Atc_Cancel;

   function Atc_Leave (Atc : Long_Integer) return Integer is
      Trig  : Integer;
      Exc_K : Integer;
   begin
      if Atc = 0 then
         return 0;
      end if;
      Atc_Cleanup_Common (Atc, Trig, Exc_K);
      if Trig /= 0 and then Exc_K /= 0 then
         if Exc_K = 1 then
            declare
               Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
            begin
               Ada_Pir_Memcpy (Scratch, Atc + ATC_OFF_EXC, EXC_OCC_SIZE);
               Free_Addr (Atc);
               Ada_Pir_Raise_Occ (Scratch);
            end;
         elsif Exc_K = 2 then
            Free_Addr (Atc);
            Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
         else
            Free_Addr (Atc);
            Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
         end if;
      end if;
      Free_Addr (Atc);
      if Trig /= 0 then
         return 1;
      end if;
      return 0;
   end Atc_Leave;

end Ada95_Rt_Conc;
