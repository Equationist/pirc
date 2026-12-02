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

   -- TLS slots (0..4 owned by Ada95_Rt_Sys; 8..15 owned by Ada95_Rt_Conc)
   TLS_REQ_ACTIVE  : constant := 8;
   TLS_REQ_TARGET  : constant := 9;
   TLS_REQ_IDX     : constant := 10;
   TLS_REQ_KIND    : constant := 11; -- 0=task, 1=protected
   TLS_REQ_ABORT   : constant := 12; -- 0=no abort, 1=with abort
   TLS_ATC_TOP     : constant := 13; -- linked stack of active ATC frames
   TLS_MAIN_WAKE   : constant := 14; -- lazy { mtx, cv } for main thread (Task_Self = 0)
   TLS_EXC_SCRATCH : constant := 15; -- lazy 272-byte scratch buffer for Ada_Pir_Raise_Occ

   -- Unified Call_Node Layout (312 bytes) for both task & protected entry queues:
   --   off   0: next       (i64)
   --   off   8: params     (i64 / pkt ptr)
   --   off  16: done       (i32: 0=queued, 1=accepted, 2=done_ok, 3=done_exc,
   --                             4=requeued, 5=aborted/target_dead, 6=caller_aborted)
   --   off  20: req_kind   (i32: 0=task, 1=protected)
   --   off  24: req_target (i64)
   --   off  32: req_idx    (i32)
   --   off  36: req_abort  (i32)
   --   off  40: exc_occ    (272 bytes: 40..311)
   CN_OFF_NEXT       : constant := 0;
   CN_OFF_PARAMS     : constant := 8;
   CN_OFF_DONE       : constant := 16;
   CN_OFF_REQ_KIND   : constant := 20;
   CN_OFF_REQ_TARGET : constant := 24;
   CN_OFF_REQ_IDX    : constant := 32;
   CN_OFF_REQ_ABORT  : constant := 36;
   CN_OFF_EXC        : constant := 40;
   CN_SIZE           : constant := 312;

   CALL_QUEUED          : constant := 0;
   CALL_ACCEPTED        : constant := 1;
   CALL_DONE_OK         : constant := 2;
   CALL_DONE_EXC        : constant := 3;
   CALL_REQUEUED        : constant := 4;
   CALL_ABORTED         : constant := 5;
   CALL_CANCELLED_ABORT : constant := 6;

   -- Protected Object Header Layout (64 bytes):
   --   off  0: mtx          (i64)
   --   off  8: cv           (i64)
   --   off 16: obj_ptr      (i64)
   --   off 24: num_entries  (i32)
   --   off 28: pad          (i32)
   --   off 32: barrier_tbl  (i64 -> [num_entries x ptr])
   --   off 40: body_tbl     (i64 -> [num_entries x ptr])
   --   off 48: queue_heads  (i64 -> [num_entries x ptr])
   --   off 56: queue_counts (i64 -> [num_entries x i32])
   PROT_OFF_MTX    : constant := 0;
   PROT_OFF_CV     : constant := 8;
   PROT_OFF_OBJ    : constant := 16;
   PROT_OFF_NE     : constant := 24;
   PROT_OFF_BTBL   : constant := 32;
   PROT_OFF_BODYT  : constant := 40;
   PROT_OFF_QH     : constant := 48;
   PROT_OFF_QC     : constant := 56;
   PROT_SIZE       : constant := 64;

   -- Task Entry Queue Header (24 bytes per entry):
   --   off  0: head  (i64)
   --   off  8: tail  (i64)
   --   off 16: count (i32)
   --   off 20: pad   (i32)
   EQ_OFF_HEAD  : constant := 0;
   EQ_OFF_TAIL  : constant := 8;
   EQ_OFF_COUNT : constant := 16;
   EQ_SIZE      : constant := 24;

   -- Master Record Layout (48 bytes):
   --   off  0: mtx              (i64)
   --   off  8: cv               (i64)
   --   off 16: task_head        (i64)
   --   off 24: total_count      (i32)
   --   off 28: completed_count  (i32)
   --   off 32: term_wait_count  (i32)
   --   off 36: master_completed (i32)
   --   off 40: should_terminate (i32)
   --   off 44: pad              (i32)
   MST_OFF_MTX         : constant := 0;
   MST_OFF_CV          : constant := 8;
   MST_OFF_TASK_HEAD   : constant := 16;
   MST_OFF_TOTAL       : constant := 24;
   MST_OFF_COMPLETED   : constant := 28;
   MST_OFF_TERM_WAIT   : constant := 32;
   MST_OFF_COMPLETED_M : constant := 36;
   MST_OFF_SHOULD_TERM : constant := 40;
   MST_SIZE            : constant := 48;

   -- Task Control Block (TCB, 144 bytes):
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
   --   off 136: pad           (i64)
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
   TCB_SIZE              : constant := 144;

   -- Cooperative ATC Frame Layout (96 bytes):
   --   off  0: wake_mtx  (i64)
   --   off  8: wake_cv   (i64)
   --   off 16: zero_fn   (i64: ALWAYS 0, distinguishes ATC helper from TCB in Task_Trampoline)
   --   off 24: magic     (i64: ATC_MAGIC)
   --   off 32: prev      (i64: previous frame on TLS_ATC_TOP stack)
   --   off 40: deadline  (i64: monotonic deadline ns for delay-ATC)
   --   off 48: kind      (i32: 0=delay, 1=entry)
   --   off 52: triggered (i32: atomic 0/1)
   --   off 56: cancelled (i32: atomic 0/1)
   --   off 60: tgt_kind  (i32: 0=task, 1=prot)
   --   off 64: target    (i64)
   --   off 72: entry_idx (i32)
   --   off 76: pad       (i32)
   --   off 80: pkt       (i64)
   --   off 88: thread    (i64)
   ATC_OFF_WAKE_MTX  : constant := 0;
   ATC_OFF_WAKE_CV   : constant := 8;
   ATC_OFF_ZERO_FN   : constant := 16;
   ATC_OFF_MAGIC     : constant := 24;
   ATC_OFF_PREV      : constant := 32;
   ATC_OFF_DEADLINE  : constant := 40;
   ATC_OFF_KIND      : constant := 48;
   ATC_OFF_TRIGGERED : constant := 52;
   ATC_OFF_CANCELLED : constant := 56;
   ATC_OFF_TGT_KIND  : constant := 60;
   ATC_OFF_TARGET    : constant := 64;
   ATC_OFF_ENTRY_IDX : constant := 72;
   ATC_OFF_PKT       : constant := 80;
   ATC_OFF_THREAD    : constant := 88;
   ATC_SIZE          : constant := 96;
   ATC_MAGIC         : constant := 1096041299;

   -- Private imports for PIR atomic helpers (already defined in ada95_rt_pir.pir)
   function Atomic_Load_I32 (Addr : Long_Integer) return Integer;
   pragma Import (C, Atomic_Load_I32, "ada_pir_atomic_load_i32");

   procedure Atomic_Store_I32 (Addr : Long_Integer; Val : Integer);
   pragma Import (C, Atomic_Store_I32, "ada_pir_atomic_store_i32");

   -- Lazily initialized global environment master for library-level tasks
   Env_Master_Ptr : Long_Integer := 0;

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
   -- For task threads this is Task_Self; for the main thread it is a lazy 16-byte record.
   function Get_Thread_Wake_Rec return Long_Integer is
      Self : constant Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      W    : Long_Integer;
   begin
      if Self /= 0 then
         return Self;
      end if;
      W := Ada_Pir_Tls_Get (TLS_MAIN_WAKE);
      if W = 0 then
         W := Alloc_Addr (16);
         Ada_Pir_Store_I64 (W, Pir_Os_Mutex_New (0));
         Ada_Pir_Store_I64 (W + 8, Pir_Os_Cond_New);
         Ada_Pir_Tls_Set (TLS_MAIN_WAKE, W);
      end if;
      return W;
   end Get_Thread_Wake_Rec;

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
      return Node;
   end Alloc_Call_Node;

   -- Forward declaration for cross-kind requeue dispatcher
   procedure Do_Call_Loop
     (Init_Kind   : Integer;
      Init_Target : Long_Integer;
      Init_Idx    : Integer;
      Params      : Long_Integer);

   -- =========================================================================
   -- Task Entry Queue & Open-Entry Helpers (caller must hold Task.Mtx)
   -- =========================================================================

   procedure Task_Queue_Enqueue (T : Long_Integer; EIdx : Integer; Node : Long_Integer) is
      Alloc_NE : constant Integer := Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE);
      Qs       : constant Long_Integer := Ada_Pir_Load_I64 (T + TCB_OFF_QUEUES);
      Q        : Long_Integer;
      Tail     : Long_Integer;
      Cnt      : Integer;
   begin
      if EIdx < 0 or else EIdx >= Alloc_NE then
         return;
      end if;
      Q := Qs + Long_Integer (EIdx) * EQ_SIZE;
      Ada_Pir_Store_I64 (Node + CN_OFF_NEXT, 0);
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
   end Task_Queue_Enqueue;

   function Task_Queue_Dequeue (T : Long_Integer; EIdx : Integer) return Long_Integer is
      Alloc_NE : constant Integer := Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE);
      Qs       : constant Long_Integer := Ada_Pir_Load_I64 (T + TCB_OFF_QUEUES);
      Q        : Long_Integer;
      Head     : Long_Integer;
      Nxt      : Long_Integer;
      Cnt      : Integer;
   begin
      if EIdx < 0 or else EIdx >= Alloc_NE then
         return 0;
      end if;
      Q := Qs + Long_Integer (EIdx) * EQ_SIZE;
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
   end Task_Queue_Dequeue;

   function Task_Queue_Remove (T : Long_Integer; EIdx : Integer; Node : Long_Integer) return Boolean is
      Alloc_NE : constant Integer := Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE);
      Qs       : constant Long_Integer := Ada_Pir_Load_I64 (T + TCB_OFF_QUEUES);
      Q        : Long_Integer;
      Prev     : Long_Integer := 0;
      Cur      : Long_Integer;
      Nxt      : Long_Integer;
      Cnt      : Integer;
   begin
      if EIdx < 0 or else EIdx >= Alloc_NE then
         return False;
      end if;
      Q := Qs + Long_Integer (EIdx) * EQ_SIZE;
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
         Cur := Ada_Pir_Load_I64 (Cur + CN_OFF_NEXT);
      end loop;
      return False;
   end Task_Queue_Remove;

   function Task_Queue_Count_Locked (T : Long_Integer; EIdx : Integer) return Integer is
      Alloc_NE : constant Integer := Ada_Pir_Load_I32 (T + TCB_OFF_ALLOC_NE);
      Qs       : constant Long_Integer := Ada_Pir_Load_I64 (T + TCB_OFF_QUEUES);
   begin
      if EIdx < 0 or else EIdx >= Alloc_NE then
         return 0;
      end if;
      return Ada_Pir_Load_I32 (Qs + Long_Integer (EIdx) * EQ_SIZE + EQ_OFF_COUNT);
   end Task_Queue_Count_Locked;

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

   -- Clear cur_call tracking on Self (caller must NOT hold Target.Mtx or Prot.Mtx)
   procedure Clear_Self_Cur_Call (Self : Long_Integer) is
      SMtx : Long_Integer;
   begin
      if Self = 0 then
         return;
      end if;
      SMtx := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Pir_Os_Mutex_Lock (SMtx);
      Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_KIND, 0);
      Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_IDX, 0);
      Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_TGT, 0);
      Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_NODE, 0);
      Pir_Os_Mutex_Unlock (SMtx);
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
      QH : Long_Integer;
      QC : Long_Integer;
   begin
      if NE <= 0 then
         NE := 1;
      end if;
      QH := Pir_Os_Calloc (Long_Integer (NE), 8);
      QC := Pir_Os_Calloc (Long_Integer (NE), 4);
      Ada_Pir_Store_I64 (H + PROT_OFF_MTX,   Pir_Os_Mutex_New (1));
      Ada_Pir_Store_I64 (H + PROT_OFF_CV,    Pir_Os_Cond_New);
      Ada_Pir_Store_I64 (H + PROT_OFF_OBJ,   Obj_Ptr);
      Ada_Pir_Store_I32 (H + PROT_OFF_NE,    Num_Entries);
      Ada_Pir_Store_I32 (H + 28,             0);
      Ada_Pir_Store_I64 (H + PROT_OFF_BTBL,  Barrier_Tbl);
      Ada_Pir_Store_I64 (H + PROT_OFF_BODYT, Body_Tbl);
      Ada_Pir_Store_I64 (H + PROT_OFF_QH,    QH);
      Ada_Pir_Store_I64 (H + PROT_OFF_QC,    QC);
      return H;
   end Prot_Create;

   procedure Prot_Destroy (Hdr : Long_Integer) is
   begin
      if Hdr = 0 then
         return;
      end if;
      Pir_Os_Cond_Free (Ada_Pir_Load_I64 (Hdr + PROT_OFF_CV));
      Pir_Os_Mutex_Free (Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX));
      Free_Addr (Ada_Pir_Load_I64 (Hdr + PROT_OFF_QH));
      Free_Addr (Ada_Pir_Load_I64 (Hdr + PROT_OFF_QC));
      Free_Addr (Hdr);
   end Prot_Destroy;

   procedure Prot_Lock (Hdr : Long_Integer) is
   begin
      if Hdr /= 0 then
         Pir_Os_Mutex_Lock (Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX));
      end if;
   end Prot_Lock;

   procedure Prot_Unlock (Hdr : Long_Integer) is
   begin
      if Hdr /= 0 then
         Pir_Os_Mutex_Unlock (Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX));
      end if;
   end Prot_Unlock;

   procedure Enqueue_Prot_Node (Hdr : Long_Integer; EIdx : Integer; Node : Long_Integer) is
      QH  : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_QH);
      QC  : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_QC);
      Cur : Long_Integer := Ada_Pir_Load_I64 (QH + Long_Integer (EIdx) * 8);
      Cnt : constant Integer := Ada_Pir_Load_I32 (QC + Long_Integer (EIdx) * 4);
   begin
      Ada_Pir_Store_I64 (Node + CN_OFF_NEXT, 0);
      if Cur = 0 then
         Ada_Pir_Store_I64 (QH + Long_Integer (EIdx) * 8, Node);
      else
         while Ada_Pir_Load_I64 (Cur + CN_OFF_NEXT) /= 0 loop
            Cur := Ada_Pir_Load_I64 (Cur + CN_OFF_NEXT);
         end loop;
         Ada_Pir_Store_I64 (Cur + CN_OFF_NEXT, Node);
      end if;
      Ada_Pir_Store_I32 (QC + Long_Integer (EIdx) * 4, Cnt + 1);
   end Enqueue_Prot_Node;

   function Dequeue_Prot_Node (Hdr : Long_Integer; EIdx : Integer) return Long_Integer is
      QH   : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_QH);
      QC   : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_QC);
      Head : constant Long_Integer := Ada_Pir_Load_I64 (QH + Long_Integer (EIdx) * 8);
      Cnt  : constant Integer := Ada_Pir_Load_I32 (QC + Long_Integer (EIdx) * 4);
   begin
      if Head = 0 then
         return 0;
      end if;
      Ada_Pir_Store_I64 (QH + Long_Integer (EIdx) * 8, Ada_Pir_Load_I64 (Head + CN_OFF_NEXT));
      Ada_Pir_Store_I64 (Head + CN_OFF_NEXT, 0);
      if Cnt > 0 then
         Ada_Pir_Store_I32 (QC + Long_Integer (EIdx) * 4, Cnt - 1);
      end if;
      return Head;
   end Dequeue_Prot_Node;

   function Remove_Prot_Node (Hdr : Long_Integer; EIdx : Integer; Node : Long_Integer) return Boolean is
      QH   : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_QH);
      QC   : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_QC);
      Prev : Long_Integer := 0;
      Cur  : Long_Integer := Ada_Pir_Load_I64 (QH + Long_Integer (EIdx) * 8);
      Nxt  : Long_Integer;
      Cnt  : Integer;
   begin
      while Cur /= 0 loop
         if Cur = Node then
            Nxt := Ada_Pir_Load_I64 (Cur + CN_OFF_NEXT);
            if Prev = 0 then
               Ada_Pir_Store_I64 (QH + Long_Integer (EIdx) * 8, Nxt);
            else
               Ada_Pir_Store_I64 (Prev + CN_OFF_NEXT, Nxt);
            end if;
            Ada_Pir_Store_I64 (Cur + CN_OFF_NEXT, 0);
            Cnt := Ada_Pir_Load_I32 (QC + Long_Integer (EIdx) * 4);
            if Cnt > 0 then
               Ada_Pir_Store_I32 (QC + Long_Integer (EIdx) * 4, Cnt - 1);
            end if;
            return True;
         end if;
         Prev := Cur;
         Cur := Ada_Pir_Load_I64 (Cur + CN_OFF_NEXT);
      end loop;
      return False;
   end Remove_Prot_Node;

   -- Service all open non-empty entry queues while mutex is held (proxy execution).
   -- Exceptions raised inside a proxied entry body are trapped into Node.exc_occ and
   -- delivered to the waiting caller without propagating into the servicing task.
   procedure Service_Prot_Queues (Hdr : Long_Integer) is
      NE    : constant Integer := Ada_Pir_Load_I32 (Hdr + PROT_OFF_NE);
      Obj   : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_OBJ);
      BTbl  : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_BTBL);
      BodyT : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_BODYT);
      QC    : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_QC);
      Cv    : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_CV);
      Again : Boolean := True;
      BFn   : Long_Integer;
      EFn   : Long_Integer;
      Node  : Long_Integer;
      Rc    : Integer;
   begin
      while Again loop
         Again := False;
         for I in 0 .. NE - 1 loop
            if Ada_Pir_Load_I32 (QC + Long_Integer (I) * 4) > 0 then
               BFn := Ada_Pir_Load_I64 (BTbl + Long_Integer (I) * 8);
               if BFn = 0 or else Ada_Pir_Call_Prot_Barrier_Idx (BFn, Obj, I) /= 0 then
                  Node := Dequeue_Prot_Node (Hdr, I);
                  if Node /= 0 then
                     Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ACCEPTED);
                     Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                     EFn := Ada_Pir_Load_I64 (BodyT + Long_Integer (I) * 8);
                     Rc := 0;
                     if EFn /= 0 then
                        Rc := Ada_Pir_Call_Prot_Entry_Idx
                          (EFn, Obj, Ada_Pir_Load_I64 (Node + CN_OFF_PARAMS), I, Node + CN_OFF_EXC);
                     end if;
                     if Rc /= 0 then
                        -- Exception occurrence was copied directly into Node + CN_OFF_EXC
                        Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                        Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_DONE_EXC);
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
                              Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_QUEUED);
                              Enqueue_Prot_Node (Hdr, T_Idx, Node);
                           else
                              Ada_Pir_Store_I32 (Node + CN_OFF_REQ_KIND, T_Kind);
                              Ada_Pir_Store_I64 (Node + CN_OFF_REQ_TARGET, T_Tgt);
                              Ada_Pir_Store_I32 (Node + CN_OFF_REQ_IDX, T_Idx);
                              Ada_Pir_Store_I32 (Node + CN_OFF_REQ_ABORT, T_Abt);
                              Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_REQUEUED);
                              Pir_Os_Cond_Broadcast (Cv);
                           end if;
                        end;
                     else
                        Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_DONE_OK);
                        Pir_Os_Cond_Broadcast (Cv);
                     end if;
                     Again := True;
                     exit;
                  end if;
               end if;
            end if;
         end loop;
      end loop;
   end Service_Prot_Queues;

   procedure Prot_Unlock_And_Service (Hdr : Long_Integer) is
   begin
      if Hdr /= 0 then
         Service_Prot_Queues (Hdr);
         Pir_Os_Mutex_Unlock (Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX));
      end if;
   end Prot_Unlock_And_Service;

   -- Wait for a queued protected call node to finish (Mtx must be held on entry;
   -- Mtx is ALWAYS unlocked and Node is ALWAYS freed on return).
   -- If requeued externally, delegates to Do_Call_Loop.
   procedure Finish_Prot_Node_Locked (Hdr : Long_Integer; Node : Long_Integer; Pkt : Long_Integer) is
      Mtx  : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX);
      Cv   : constant Long_Integer := Ada_Pir_Load_I64 (Hdr + PROT_OFF_CV);
      Self : constant Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      St   : Integer;
   begin
      while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
         Pir_Os_Cond_Wait (Cv, Mtx);
      end loop;
      St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
      if St = CALL_DONE_EXC then
         declare
            Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
         begin
            Ada_Pir_Memcpy (Scratch, Node + CN_OFF_EXC, EXC_OCC_SIZE);
            Free_Addr (Node);
            Pir_Os_Mutex_Unlock (Mtx);
            Clear_Self_Cur_Call (Self);
            Ada_Pir_Raise_Occ (Scratch);
         end;
      elsif St = CALL_CANCELLED_ABORT then
         Free_Addr (Node);
         Pir_Os_Mutex_Unlock (Mtx);
         Clear_Self_Cur_Call (Self);
         Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
      elsif St = CALL_REQUEUED then
         declare
            N_Kind : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
            N_Tgt  : constant Long_Integer := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
            N_Idx  : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
         begin
            Free_Addr (Node);
            Pir_Os_Mutex_Unlock (Mtx);
            Clear_Self_Cur_Call (Self);
            Do_Call_Loop (N_Kind, N_Tgt, N_Idx, Pkt);
         end;
      else
         Free_Addr (Node);
         Pir_Os_Mutex_Unlock (Mtx);
         Clear_Self_Cur_Call (Self);
      end if;
   end Finish_Prot_Node_Locked;

   procedure Prot_Entry_Call (Hdr : Long_Integer; Entry_Idx : Integer; Pkt : Long_Integer) is
   begin
      Do_Call_Loop (1, Hdr, Entry_Idx, Pkt);
   end Prot_Entry_Call;

   function Prot_Entry_Call_Cond (Hdr : Long_Integer; Entry_Idx : Integer; Pkt : Long_Integer) return Integer is
      Mtx   : Long_Integer;
      Obj   : Long_Integer;
      BTbl  : Long_Integer;
      BodyT : Long_Integer;
      QC    : Long_Integer;
      BFn   : Long_Integer;
      EFn   : Long_Integer;
      Exc_B : Long_Integer;
      Rc    : Integer;
   begin
      if Hdr = 0 then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;
      Mtx   := Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX);
      Obj   := Ada_Pir_Load_I64 (Hdr + PROT_OFF_OBJ);
      BTbl  := Ada_Pir_Load_I64 (Hdr + PROT_OFF_BTBL);
      BodyT := Ada_Pir_Load_I64 (Hdr + PROT_OFF_BODYT);
      QC    := Ada_Pir_Load_I64 (Hdr + PROT_OFF_QC);

      Pir_Os_Mutex_Lock (Mtx);
      BFn := Ada_Pir_Load_I64 (BTbl + Long_Integer (Entry_Idx) * 8);
      if Ada_Pir_Load_I32 (QC + Long_Integer (Entry_Idx) * 4) = 0
        and then (BFn = 0 or else Ada_Pir_Call_Prot_Barrier_Idx (BFn, Obj, Entry_Idx) /= 0)
      then
         Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
         EFn := Ada_Pir_Load_I64 (BodyT + Long_Integer (Entry_Idx) * 8);
         Rc := 0;
         Exc_B := Alloc_Addr (EXC_OCC_SIZE);
         if EFn /= 0 then
            Rc := Ada_Pir_Call_Prot_Entry_Idx (EFn, Obj, Pkt, Entry_Idx, Exc_B);
         end if;
         if Rc /= 0 then
            Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
            Service_Prot_Queues (Hdr);
            Pir_Os_Mutex_Unlock (Mtx);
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
               Node   : Long_Integer;
            begin
               Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
               if T_Kind = 1 and then T_Tgt = Hdr then
                  Node := Alloc_Call_Node (Pkt);
                  Enqueue_Prot_Node (Hdr, T_Idx, Node);
                  Service_Prot_Queues (Hdr);
                  Finish_Prot_Node_Locked (Hdr, Node, Pkt);
               else
                  Service_Prot_Queues (Hdr);
                  Pir_Os_Mutex_Unlock (Mtx);
                  Do_Call_Loop (T_Kind, T_Tgt, T_Idx, Pkt);
               end if;
               return 1;
            end;
         end if;
         Service_Prot_Queues (Hdr);
         Pir_Os_Mutex_Unlock (Mtx);
         return 1;
      end if;
      Pir_Os_Mutex_Unlock (Mtx);
      return 0;
   end Prot_Entry_Call_Cond;

   function Prot_Entry_Call_Timed
     (Hdr       : Long_Integer;
      Entry_Idx : Integer;
      Pkt       : Long_Integer;
      Delay_Ns  : Long_Integer) return Integer
   is
      Mtx      : Long_Integer;
      Cv       : Long_Integer;
      Obj      : Long_Integer;
      BTbl     : Long_Integer;
      BodyT    : Long_Integer;
      QC       : Long_Integer;
      BFn      : Long_Integer;
      EFn      : Long_Integer;
      Exc_B    : Long_Integer;
      Node     : Long_Integer;
      Self     : Long_Integer;
      Deadline : Long_Integer;
      Now      : Long_Integer;
      Rem_Ns   : Long_Integer;
      Rc       : Integer;
      Removed  : Boolean;
      pragma Unreferenced (Removed);
   begin
      if Delay_Ns <= 0 then
         return Prot_Entry_Call_Cond (Hdr, Entry_Idx, Pkt);
      end if;
      if Hdr = 0 then
         Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
      end if;

      Self     := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      Deadline := Pir_Os_Clock_Mono_Ns + Delay_Ns;
      Mtx      := Ada_Pir_Load_I64 (Hdr + PROT_OFF_MTX);
      Cv       := Ada_Pir_Load_I64 (Hdr + PROT_OFF_CV);
      Obj      := Ada_Pir_Load_I64 (Hdr + PROT_OFF_OBJ);
      BTbl     := Ada_Pir_Load_I64 (Hdr + PROT_OFF_BTBL);
      BodyT    := Ada_Pir_Load_I64 (Hdr + PROT_OFF_BODYT);
      QC       := Ada_Pir_Load_I64 (Hdr + PROT_OFF_QC);

      Pir_Os_Mutex_Lock (Mtx);
      BFn := Ada_Pir_Load_I64 (BTbl + Long_Integer (Entry_Idx) * 8);
      if Ada_Pir_Load_I32 (QC + Long_Integer (Entry_Idx) * 4) = 0
        and then (BFn = 0 or else Ada_Pir_Call_Prot_Barrier_Idx (BFn, Obj, Entry_Idx) /= 0)
      then
         Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
         EFn := Ada_Pir_Load_I64 (BodyT + Long_Integer (Entry_Idx) * 8);
         Rc := 0;
         Exc_B := Alloc_Addr (EXC_OCC_SIZE);
         if EFn /= 0 then
            Rc := Ada_Pir_Call_Prot_Entry_Idx (EFn, Obj, Pkt, Entry_Idx, Exc_B);
         end if;
         if Rc /= 0 then
            Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
            Service_Prot_Queues (Hdr);
            Pir_Os_Mutex_Unlock (Mtx);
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
            begin
               Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
               if T_Kind = 1 and then T_Tgt = Hdr then
                  Node := Alloc_Call_Node (Pkt);
                  Enqueue_Prot_Node (Hdr, T_Idx, Node);
                  Service_Prot_Queues (Hdr);
                  Finish_Prot_Node_Locked (Hdr, Node, Pkt);
               else
                  Service_Prot_Queues (Hdr);
                  Pir_Os_Mutex_Unlock (Mtx);
                  Do_Call_Loop (T_Kind, T_Tgt, T_Idx, Pkt);
               end if;
               return 1;
            end;
         end if;
         Service_Prot_Queues (Hdr);
         Pir_Os_Mutex_Unlock (Mtx);
         return 1;
      end if;

      Node := Alloc_Call_Node (Pkt);
      if Self /= 0 then
         declare
            SMtx : constant Long_Integer := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
         begin
            Pir_Os_Mutex_Lock (SMtx);
            if Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
               Pir_Os_Mutex_Unlock (SMtx);
               Pir_Os_Mutex_Unlock (Mtx);
               Free_Addr (Node);
               Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
            end if;
            Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_KIND, 2);
            Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_IDX, Entry_Idx);
            Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_TGT, Hdr);
            Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_NODE, Node);
            Pir_Os_Mutex_Unlock (SMtx);
         end;
      end if;

      Enqueue_Prot_Node (Hdr, Entry_Idx, Node);
      -- Re-evaluate barriers right after enqueue to support E'Count barriers
      Service_Prot_Queues (Hdr);

      while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED loop
         Now := Pir_Os_Clock_Mono_Ns;
         Rem_Ns := Deadline - Now;
         if Rem_Ns <= 0 then
            Removed := Remove_Prot_Node (Hdr, Entry_Idx, Node);
            Pir_Os_Mutex_Unlock (Mtx);
            Clear_Self_Cur_Call (Self);
            Free_Addr (Node);
            return 0;
         end if;
         Rc := Pir_Os_Cond_Timedwait_Ns (Cv, Mtx, Rem_Ns);
         if Rc = PIR_ERR_TIMEDOUT
           and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED
           and then Pir_Os_Clock_Mono_Ns >= Deadline
         then
            Removed := Remove_Prot_Node (Hdr, Entry_Idx, Node);
            Pir_Os_Mutex_Unlock (Mtx);
            Clear_Self_Cur_Call (Self);
            Free_Addr (Node);
            return 0;
         end if;
      end loop;

      -- Accepted/serviced just in time; finish waiting & handle result/requeue/exc
      Finish_Prot_Node_Locked (Hdr, Node, Pkt);
      return 1;
   end Prot_Entry_Call_Timed;

   function Prot_Entry_Count (Hdr : Long_Integer; Entry_Idx : Integer) return Integer is
      NE : Integer;
      QC : Long_Integer;
   begin
      if Hdr = 0 then
         return 0;
      end if;
      NE := Ada_Pir_Load_I32 (Hdr + PROT_OFF_NE);
      if Entry_Idx < 0 or else Entry_Idx >= NE then
         return 0;
      end if;
      QC := Ada_Pir_Load_I64 (Hdr + PROT_OFF_QC);
      return Ada_Pir_Load_I32 (QC + Long_Integer (Entry_Idx) * 4);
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
   -- Unified Entry Call + Requeue Dispatcher (Task <-> Protected)
   -- =========================================================================

   procedure Do_Call_Loop
     (Init_Kind   : Integer;
      Init_Target : Long_Integer;
      Init_Idx    : Integer;
      Params      : Long_Integer)
   is
      Cur_Kind : Integer := Init_Kind;
      Cur_Tgt  : Long_Integer := Init_Target;
      Cur_Idx  : Integer := Init_Idx;
      Self     : constant Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
   begin
      loop
         if Cur_Kind = 0 then
            -- Task entry call
            if Cur_Tgt = 0 then
               Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
            end if;
            declare
               Mtx     : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + TCB_OFF_MTX);
               Cv      : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + TCB_OFF_CV);
               Node    : constant Long_Integer := Alloc_Call_Node (Params);
               St      : Integer;
               Removed : Boolean;
               pragma Unreferenced (Removed);
            begin
               if Self /= 0 then
                  declare
                     SMtx : constant Long_Integer := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
                  begin
                     Pir_Os_Mutex_Lock (SMtx);
                     if Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
                        Pir_Os_Mutex_Unlock (SMtx);
                        Free_Addr (Node);
                        Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
                     end if;
                     Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_KIND, 1);
                     Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_IDX, Cur_Idx);
                     Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_TGT, Cur_Tgt);
                     Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_NODE, Node);
                     Pir_Os_Mutex_Unlock (SMtx);
                  end;
               end if;

               Pir_Os_Mutex_Lock (Mtx);
               if Ada_Pir_Load_I32 (Cur_Tgt + TCB_OFF_STATE) >= 2
                 or else Atomic_Load_I32 (Cur_Tgt + TCB_OFF_ABNORMAL) /= 0
               then
                  Pir_Os_Mutex_Unlock (Mtx);
                  Clear_Self_Cur_Call (Self);
                  Free_Addr (Node);
                  Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
               end if;

               Task_Queue_Enqueue (Cur_Tgt, Cur_Idx, Node);
               -- Re-check caller abort after enqueueing (closes race with Task_Abort)
               if Self /= 0 and then Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
                  Removed := Task_Queue_Remove (Cur_Tgt, Cur_Idx, Node);
                  Pir_Os_Mutex_Unlock (Mtx);
                  Clear_Self_Cur_Call (Self);
                  Free_Addr (Node);
                  Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
               end if;

               Pir_Os_Cond_Broadcast (Cv);
               while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
                  if Ada_Pir_Load_I32 (Cur_Tgt + TCB_OFF_STATE) >= 2
                    and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED
                  then
                     if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED then
                        Removed := Task_Queue_Remove (Cur_Tgt, Cur_Idx, Node);
                     end if;
                     Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ABORTED);
                     exit;
                  end if;
                  Pir_Os_Cond_Wait (Cv, Mtx);
               end loop;

               St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
               if St = CALL_DONE_EXC then
                  declare
                     Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
                  begin
                     Ada_Pir_Memcpy (Scratch, Node + CN_OFF_EXC, EXC_OCC_SIZE);
                     Pir_Os_Mutex_Unlock (Mtx);
                     Clear_Self_Cur_Call (Self);
                     Free_Addr (Node);
                     Ada_Pir_Raise_Occ (Scratch);
                  end;
               elsif St = CALL_ABORTED then
                  Pir_Os_Mutex_Unlock (Mtx);
                  Clear_Self_Cur_Call (Self);
                  Free_Addr (Node);
                  Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
               elsif St = CALL_CANCELLED_ABORT then
                  Pir_Os_Mutex_Unlock (Mtx);
                  Clear_Self_Cur_Call (Self);
                  Free_Addr (Node);
                  Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
               elsif St = CALL_REQUEUED then
                  Cur_Kind := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
                  Cur_Tgt  := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
                  Cur_Idx  := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
                  Pir_Os_Mutex_Unlock (Mtx);
                  Clear_Self_Cur_Call (Self);
                  Free_Addr (Node);
               else
                  Pir_Os_Mutex_Unlock (Mtx);
                  Clear_Self_Cur_Call (Self);
                  Free_Addr (Node);
                  return;
               end if;
            end;
         else
            -- Protected entry call
            if Cur_Tgt = 0 then
               Ada_Pir_Raise_Id (EXC_PROGRAM_ERROR);
            end if;
            declare
               Mtx   : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_MTX);
               Cv    : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_CV);
               Obj   : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_OBJ);
               BTbl  : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_BTBL);
               BodyT : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_BODYT);
               QC    : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_QC);
               BFn   : Long_Integer;
               EFn   : Long_Integer;
               Exc_B : Long_Integer;
               Node  : Long_Integer;
               St    : Integer;
               Rc    : Integer;
               Do_Wait_Node : Boolean := False;
               Wait_Idx     : Integer := Cur_Idx;
            begin
               Pir_Os_Mutex_Lock (Mtx);
               BFn := Ada_Pir_Load_I64 (BTbl + Long_Integer (Cur_Idx) * 8);
               if Ada_Pir_Load_I32 (QC + Long_Integer (Cur_Idx) * 4) = 0
                 and then (BFn = 0 or else Ada_Pir_Call_Prot_Barrier_Idx (BFn, Obj, Cur_Idx) /= 0)
               then
                  Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                  EFn := Ada_Pir_Load_I64 (BodyT + Long_Integer (Cur_Idx) * 8);
                  Rc := 0;
                  Exc_B := Alloc_Addr (EXC_OCC_SIZE);
                  if EFn /= 0 then
                     Rc := Ada_Pir_Call_Prot_Entry_Idx (EFn, Obj, Params, Cur_Idx, Exc_B);
                  end if;
                  if Rc /= 0 then
                     Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                     Service_Prot_Queues (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (Mtx);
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
                     begin
                        Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                        if T_Kind = 1 and then T_Tgt = Cur_Tgt then
                           -- Internal requeue stays inside protected action
                           Do_Wait_Node := True;
                           Wait_Idx := T_Idx;
                        else
                           Service_Prot_Queues (Cur_Tgt);
                           Pir_Os_Mutex_Unlock (Mtx);
                           Cur_Kind := T_Kind;
                           Cur_Tgt  := T_Tgt;
                           Cur_Idx  := T_Idx;
                        end if;
                     end;
                  else
                     Service_Prot_Queues (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (Mtx);
                     return;
                  end if;
               else
                  Do_Wait_Node := True;
                  Wait_Idx := Cur_Idx;
               end if;

               if Do_Wait_Node then
                  Node := Alloc_Call_Node (Params);
                  if Self /= 0 then
                     declare
                        SMtx : constant Long_Integer := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
                     begin
                        Pir_Os_Mutex_Lock (SMtx);
                        if Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
                           Pir_Os_Mutex_Unlock (SMtx);
                           Pir_Os_Mutex_Unlock (Mtx);
                           Free_Addr (Node);
                           Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
                        end if;
                        Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_KIND, 2);
                        Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_IDX, Wait_Idx);
                        Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_TGT, Cur_Tgt);
                        Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_NODE, Node);
                        Pir_Os_Mutex_Unlock (SMtx);
                     end;
                  end if;

                  Enqueue_Prot_Node (Cur_Tgt, Wait_Idx, Node);
                  -- Re-evaluate barriers right after enqueue to support E'Count barriers
                  Service_Prot_Queues (Cur_Tgt);

                  while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
                     Pir_Os_Cond_Wait (Cv, Mtx);
                  end loop;

                  St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
                  if St = CALL_DONE_EXC then
                     declare
                        Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
                     begin
                        Ada_Pir_Memcpy (Scratch, Node + CN_OFF_EXC, EXC_OCC_SIZE);
                        Free_Addr (Node);
                        Pir_Os_Mutex_Unlock (Mtx);
                        Clear_Self_Cur_Call (Self);
                        Ada_Pir_Raise_Occ (Scratch);
                     end;
                  elsif St = CALL_CANCELLED_ABORT then
                     Free_Addr (Node);
                     Pir_Os_Mutex_Unlock (Mtx);
                     Clear_Self_Cur_Call (Self);
                     Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
                  elsif St = CALL_REQUEUED then
                     Cur_Kind := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
                     Cur_Tgt  := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
                     Cur_Idx  := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
                     Free_Addr (Node);
                     Pir_Os_Mutex_Unlock (Mtx);
                     Clear_Self_Cur_Call (Self);
                  else
                     Free_Addr (Node);
                     Pir_Os_Mutex_Unlock (Mtx);
                     Clear_Self_Cur_Call (Self);
                     return;
                  end if;
               end if;
            end;
         end if;
      end loop;
   end Do_Call_Loop;

   -- =========================================================================
   -- Masters, Tasks & Quiescence Termination (RM 9.2, 9.3, 9.7.1, 9.8)
   -- Strict lock order: Master.Mtx -> Task.Mtx (NEVER reversed!)
   -- =========================================================================

   -- Caller MUST hold Master.Mtx (and NO Task.Mtx).
   -- Checks whether the master has completed and every dependent task is either
   -- terminated or waiting at an open terminate alternative; if so, wakes them.
   procedure Master_Check_Quiescence_Locked (M : Long_Integer) is
      Total     : constant Integer := Ada_Pir_Load_I32 (M + MST_OFF_TOTAL);
      Completed : constant Integer := Ada_Pir_Load_I32 (M + MST_OFF_COMPLETED);
      Term_Wait : constant Integer := Ada_Pir_Load_I32 (M + MST_OFF_TERM_WAIT);
      U         : Long_Integer;
      UMtx      : Long_Integer;
      UCv       : Long_Integer;
      All_Quiet : Boolean := True;
   begin
      if Ada_Pir_Load_I32 (M + MST_OFF_COMPLETED_M) = 0 then
         return;
      end if;
      if Ada_Pir_Load_I32 (M + MST_OFF_SHOULD_TERM) /= 0 then
         return;
      end if;
      if Completed + Term_Wait < Total then
         return;
      end if;

      -- Verify each dependent task under its own lock (Master.Mtx -> U.Mtx)
      U := Ada_Pir_Load_I64 (M + MST_OFF_TASK_HEAD);
      while U /= 0 loop
         UMtx := Ada_Pir_Load_I64 (U + TCB_OFF_MTX);
         Pir_Os_Mutex_Lock (UMtx);
         if Ada_Pir_Load_I32 (U + TCB_OFF_STATE) < 2
           and then Ada_Pir_Load_I32 (U + TCB_OFF_AT_TERM) = 0
         then
            All_Quiet := False;
         end if;
         Pir_Os_Mutex_Unlock (UMtx);
         if not All_Quiet then
            return;
         end if;
         U := Ada_Pir_Load_I64 (U + TCB_OFF_NEXT_IN_MST);
      end loop;

      Ada_Pir_Store_I32 (M + MST_OFF_SHOULD_TERM, 1);
      U := Ada_Pir_Load_I64 (M + MST_OFF_TASK_HEAD);
      while U /= 0 loop
         UMtx := Ada_Pir_Load_I64 (U + TCB_OFF_MTX);
         UCv  := Ada_Pir_Load_I64 (U + TCB_OFF_CV);
         Pir_Os_Mutex_Lock (UMtx);
         if Ada_Pir_Load_I32 (U + TCB_OFF_AT_TERM) /= 0 then
            Ada_Pir_Store_I32 (U + TCB_OFF_TERM_NOW, 1);
            Pir_Os_Cond_Broadcast (UCv);
         end if;
         Pir_Os_Mutex_Unlock (UMtx);
         U := Ada_Pir_Load_I64 (U + TCB_OFF_NEXT_IN_MST);
      end loop;
   end Master_Check_Quiescence_Locked;

   function Master_Enter return Long_Integer is
      M : constant Long_Integer := Alloc_Addr (MST_SIZE);
   begin
      Ada_Pir_Store_I64 (M + MST_OFF_MTX,         Pir_Os_Mutex_New (0));
      Ada_Pir_Store_I64 (M + MST_OFF_CV,          Pir_Os_Cond_New);
      Ada_Pir_Store_I64 (M + MST_OFF_TASK_HEAD,   0);
      Ada_Pir_Store_I32 (M + MST_OFF_TOTAL,       0);
      Ada_Pir_Store_I32 (M + MST_OFF_COMPLETED,   0);
      Ada_Pir_Store_I32 (M + MST_OFF_TERM_WAIT,   0);
      Ada_Pir_Store_I32 (M + MST_OFF_COMPLETED_M, 0);
      Ada_Pir_Store_I32 (M + MST_OFF_SHOULD_TERM, 0);
      Ada_Pir_Store_I32 (M + 44,                  0);
      return M;
   end Master_Enter;

   function Master_Env return Long_Integer is
   begin
      if Env_Master_Ptr = 0 then
         Env_Master_Ptr := Master_Enter;
      end if;
      return Env_Master_Ptr;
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

   procedure Master_Activate (Master : Long_Integer) is
      Mtx        : Long_Integer;
      Head       : Long_Integer;
      T          : Long_Integer;
      TM         : Long_Integer;
      TCv        : Long_Integer;
      Thr        : Long_Integer;
      Any_Failed : Boolean := False;
   begin
      if Master = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
      Pir_Os_Mutex_Lock (Mtx);
      Head := Ada_Pir_Load_I64 (Master + MST_OFF_TASK_HEAD);
      T := Head;
      while T /= 0 loop
         TM := Ada_Pir_Load_I64 (T + TCB_OFF_MTX);
         Pir_Os_Mutex_Lock (TM);
         if Ada_Pir_Load_I32 (T + TCB_OFF_STATE) = 0 then
            Ada_Pir_Store_I32 (T + TCB_OFF_STATE, 1);
            Thr := Pir_Os_Thread_Spawn (Ada_Pir_Task_Trampoline_Addr, T, 0, 0);
            Ada_Pir_Store_I64 (T + TCB_OFF_THREAD, Thr);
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
            Any_Failed := True;
         end if;
         Pir_Os_Mutex_Unlock (TM);
         T := Ada_Pir_Load_I64 (T + TCB_OFF_NEXT_IN_MST);
      end loop;

      if Any_Failed then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;
   end Master_Activate;

   procedure Master_Leave (Master : Long_Integer) is
      Mtx : Long_Integer;
      MCv : Long_Integer;
      T   : Long_Integer;
      Nxt : Long_Integer;
      TM  : Long_Integer;
      Thr : Long_Integer;
      Rc  : Integer;
      pragma Unreferenced (Rc);
   begin
      if Master = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
      MCv := Ada_Pir_Load_I64 (Master + MST_OFF_CV);

      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Store_I32 (Master + MST_OFF_COMPLETED_M, 1);

      -- Mark any never-activated tasks (e.g. exception before Master_Activate) as terminated
      T := Ada_Pir_Load_I64 (Master + MST_OFF_TASK_HEAD);
      while T /= 0 loop
         TM := Ada_Pir_Load_I64 (T + TCB_OFF_MTX);
         Pir_Os_Mutex_Lock (TM);
         if Ada_Pir_Load_I32 (T + TCB_OFF_STATE) = 0 then
            Ada_Pir_Store_I32 (T + TCB_OFF_STATE, 2);
            Ada_Pir_Store_I32 (T + TCB_OFF_ACTIVATED, 1);
            Ada_Pir_Store_I32 (Master + MST_OFF_COMPLETED, Ada_Pir_Load_I32 (Master + MST_OFF_COMPLETED) + 1);
         end if;
         Pir_Os_Mutex_Unlock (TM);
         T := Ada_Pir_Load_I64 (T + TCB_OFF_NEXT_IN_MST);
      end loop;

      -- Wait for all dependent tasks to complete (triggering terminate alternatives on quiescence)
      while Ada_Pir_Load_I32 (Master + MST_OFF_COMPLETED) < Ada_Pir_Load_I32 (Master + MST_OFF_TOTAL) loop
         Master_Check_Quiescence_Locked (Master);
         if Ada_Pir_Load_I32 (Master + MST_OFF_COMPLETED) >= Ada_Pir_Load_I32 (Master + MST_OFF_TOTAL) then
            exit;
         end if;
         Pir_Os_Cond_Wait (MCv, Mtx);
      end loop;
      Pir_Os_Mutex_Unlock (Mtx);

      -- Join all threads and free resources
      T := Ada_Pir_Load_I64 (Master + MST_OFF_TASK_HEAD);
      while T /= 0 loop
         Nxt := Ada_Pir_Load_I64 (T + TCB_OFF_NEXT_IN_MST);
         Thr := Ada_Pir_Load_I64 (T + TCB_OFF_THREAD);
         if Thr /= 0 then
            Rc := Pir_Os_Thread_Join (Thr);
         end if;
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

   procedure Task_Completed (Self : Long_Integer) is
      Mtx         : Long_Integer;
      Cv          : Long_Integer;
      Master      : Long_Integer;
      Was_At_Term : Integer;
      Alloc_NE    : Integer;
      Node        : Long_Integer;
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
      if Ada_Pir_Load_I32 (Self + TCB_OFF_ACTIVATED) = 0 then
         Ada_Pir_Store_I32 (Self + TCB_OFF_ACT_FAILED, 1);
      end if;
      Ada_Pir_Store_I32 (Self + TCB_OFF_ACTIVATED, 1);
      Atomic_Store_I32 (Self + TCB_OFF_STATE, 2);
      Was_At_Term := Ada_Pir_Load_I32 (Self + TCB_OFF_AT_TERM);
      Ada_Pir_Store_I32 (Self + TCB_OFF_AT_TERM, 0);
      Clear_Open_Entries (Self);

      -- Wake all callers still queued on any entry with Tasking_Error (CALL_ABORTED)
      Alloc_NE := Ada_Pir_Load_I32 (Self + TCB_OFF_ALLOC_NE);
      for I in 0 .. Alloc_NE - 1 loop
         loop
            Node := Task_Queue_Dequeue (Self, I);
            exit when Node = 0;
            Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ABORTED);
         end loop;
      end loop;

      Master := Ada_Pir_Load_I64 (Self + TCB_OFF_MASTER);
      Pir_Os_Cond_Broadcast (Cv);
      Pir_Os_Mutex_Unlock (Mtx);

      -- Notify owning master (strictly AFTER releasing Self.Mtx!)
      if Master /= 0 then
         declare
            MMtx : constant Long_Integer := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
            MCv  : constant Long_Integer := Ada_Pir_Load_I64 (Master + MST_OFF_CV);
            TW   : Integer;
         begin
            Pir_Os_Mutex_Lock (MMtx);
            Ada_Pir_Store_I32
              (Master + MST_OFF_COMPLETED,
               Ada_Pir_Load_I32 (Master + MST_OFF_COMPLETED) + 1);
            if Was_At_Term /= 0 then
               TW := Ada_Pir_Load_I32 (Master + MST_OFF_TERM_WAIT);
               if TW > 0 then
                  Ada_Pir_Store_I32 (Master + MST_OFF_TERM_WAIT, TW - 1);
               end if;
            end if;
            Master_Check_Quiescence_Locked (Master);
            Pir_Os_Cond_Broadcast (MCv);
            Pir_Os_Mutex_Unlock (MMtx);
         end;
      end if;
   end Task_Completed;

   procedure Task_Abort (Task_Ptr : Long_Integer) is
      Mtx   : Long_Integer;
      Cv    : Long_Integer;
      CK    : Integer;
      CIdx  : Integer;
      CTgt  : Long_Integer;
      CNode : Long_Integer;
   begin
      if Task_Ptr = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Task_Ptr + TCB_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Task_Ptr + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (Mtx);
      Atomic_Store_I32 (Task_Ptr + TCB_OFF_ABNORMAL, 1);
      CK    := Ada_Pir_Load_I32 (Task_Ptr + TCB_OFF_CUR_CALL_KIND);
      CIdx  := Ada_Pir_Load_I32 (Task_Ptr + TCB_OFF_CUR_CALL_IDX);
      CTgt  := Ada_Pir_Load_I64 (Task_Ptr + TCB_OFF_CUR_CALL_TGT);
      CNode := Ada_Pir_Load_I64 (Task_Ptr + TCB_OFF_CUR_CALL_NODE);
      Pir_Os_Cond_Broadcast (Cv);
      Pir_Os_Mutex_Unlock (Mtx);

      -- Cancel any currently queued entry call (strictly after releasing Task_Ptr.Mtx)
      if CK = 1 and then CTgt /= 0 and then CNode /= 0 then
         declare
            TMtx : constant Long_Integer := Ada_Pir_Load_I64 (CTgt + TCB_OFF_MTX);
            TCv  : constant Long_Integer := Ada_Pir_Load_I64 (CTgt + TCB_OFF_CV);
         begin
            Pir_Os_Mutex_Lock (TMtx);
            if Task_Queue_Remove (CTgt, CIdx, CNode) then
               Ada_Pir_Store_I32 (CNode + CN_OFF_DONE, CALL_CANCELLED_ABORT);
               Pir_Os_Cond_Broadcast (TCv);
            end if;
            Pir_Os_Mutex_Unlock (TMtx);
         end;
      elsif CK = 2 and then CTgt /= 0 and then CNode /= 0 then
         declare
            PMtx : constant Long_Integer := Ada_Pir_Load_I64 (CTgt + PROT_OFF_MTX);
            PCv  : constant Long_Integer := Ada_Pir_Load_I64 (CTgt + PROT_OFF_CV);
         begin
            Pir_Os_Mutex_Lock (PMtx);
            if Remove_Prot_Node (CTgt, CIdx, CNode) then
               Ada_Pir_Store_I32 (CNode + CN_OFF_DONE, CALL_CANCELLED_ABORT);
               Pir_Os_Cond_Broadcast (PCv);
            end if;
            Pir_Os_Mutex_Unlock (PMtx);
         end;
      end if;
   end Task_Abort;

   function Task_Self return Long_Integer is
   begin
      return Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
   end Task_Self;

   function Task_Callable (Task_Ptr : Long_Integer) return Integer is
   begin
      if Task_Ptr = 0 then
         return 0;
      end if;
      if Atomic_Load_I32 (Task_Ptr + TCB_OFF_STATE) < 2
        and then Atomic_Load_I32 (Task_Ptr + TCB_OFF_ABNORMAL) = 0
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
   begin
      Do_Call_Loop (0, Target, Entry_Idx, Params);
   end Entry_Call;

   function Entry_Call_Cond (Target : Long_Integer; Entry_Idx : Integer; Params : Long_Integer) return Integer is
      Mtx     : Long_Integer;
      Cv      : Long_Integer;
      Node    : Long_Integer;
      St      : Integer;
      Removed : Boolean;
      pragma Unreferenced (Removed);
   begin
      if Target = 0 then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;
      Mtx := Ada_Pir_Load_I64 (Target + TCB_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Target + TCB_OFF_CV);

      Pir_Os_Mutex_Lock (Mtx);
      if Ada_Pir_Load_I32 (Target + TCB_OFF_STATE) >= 2
        or else Atomic_Load_I32 (Target + TCB_OFF_ABNORMAL) /= 0
      then
         Pir_Os_Mutex_Unlock (Mtx);
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;

      if not Is_Entry_Open (Target, Entry_Idx)
        or else Task_Queue_Count_Locked (Target, Entry_Idx) > 0
      then
         Pir_Os_Mutex_Unlock (Mtx);
         return 0;
      end if;

      -- Atomically claim Target's open accept under the same lock
      Clear_Open_Entries (Target);
      Node := Alloc_Call_Node (Params);
      Task_Queue_Enqueue (Target, Entry_Idx, Node);
      Pir_Os_Cond_Broadcast (Cv);

      while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
         if Ada_Pir_Load_I32 (Target + TCB_OFF_STATE) >= 2
           and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED
         then
            if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED then
               Removed := Task_Queue_Remove (Target, Entry_Idx, Node);
            end if;
            Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ABORTED);
            exit;
         end if;
         Pir_Os_Cond_Wait (Cv, Mtx);
      end loop;

      St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
      if St = CALL_DONE_EXC then
         declare
            Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
         begin
            Ada_Pir_Memcpy (Scratch, Node + CN_OFF_EXC, EXC_OCC_SIZE);
            Pir_Os_Mutex_Unlock (Mtx);
            Free_Addr (Node);
            Ada_Pir_Raise_Occ (Scratch);
         end;
      elsif St = CALL_ABORTED then
         Pir_Os_Mutex_Unlock (Mtx);
         Free_Addr (Node);
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      elsif St = CALL_CANCELLED_ABORT then
         Pir_Os_Mutex_Unlock (Mtx);
         Free_Addr (Node);
         Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
      elsif St = CALL_REQUEUED then
         declare
            N_Kind : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
            N_Tgt  : constant Long_Integer := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
            N_Idx  : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
         begin
            Pir_Os_Mutex_Unlock (Mtx);
            Free_Addr (Node);
            Do_Call_Loop (N_Kind, N_Tgt, N_Idx, Params);
            return 1;
         end;
      else
         Pir_Os_Mutex_Unlock (Mtx);
         Free_Addr (Node);
         return 1;
      end if;
      return 1;
   end Entry_Call_Cond;

   function Entry_Call_Timed
     (Target    : Long_Integer;
      Entry_Idx : Integer;
      Params    : Long_Integer;
      Delay_Ns  : Long_Integer) return Integer
   is
      Mtx      : Long_Integer;
      Cv       : Long_Integer;
      Node     : Long_Integer;
      Self     : Long_Integer;
      Deadline : Long_Integer;
      Now      : Long_Integer;
      Rem_Ns   : Long_Integer;
      Rc       : Integer;
      St       : Integer;
      Removed  : Boolean;
      pragma Unreferenced (Removed);
   begin
      if Delay_Ns <= 0 then
         return Entry_Call_Cond (Target, Entry_Idx, Params);
      end if;
      if Target = 0 then
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;

      Self     := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      Deadline := Pir_Os_Clock_Mono_Ns + Delay_Ns;
      Mtx      := Ada_Pir_Load_I64 (Target + TCB_OFF_MTX);
      Cv       := Ada_Pir_Load_I64 (Target + TCB_OFF_CV);
      Node     := Alloc_Call_Node (Params);

      if Self /= 0 then
         declare
            SMtx : constant Long_Integer := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
         begin
            Pir_Os_Mutex_Lock (SMtx);
            if Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
               Pir_Os_Mutex_Unlock (SMtx);
               Free_Addr (Node);
               Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
            end if;
            Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_KIND, 1);
            Ada_Pir_Store_I32 (Self + TCB_OFF_CUR_CALL_IDX, Entry_Idx);
            Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_TGT, Target);
            Ada_Pir_Store_I64 (Self + TCB_OFF_CUR_CALL_NODE, Node);
            Pir_Os_Mutex_Unlock (SMtx);
         end;
      end if;

      Pir_Os_Mutex_Lock (Mtx);
      if Ada_Pir_Load_I32 (Target + TCB_OFF_STATE) >= 2
        or else Atomic_Load_I32 (Target + TCB_OFF_ABNORMAL) /= 0
      then
         Pir_Os_Mutex_Unlock (Mtx);
         Clear_Self_Cur_Call (Self);
         Free_Addr (Node);
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      end if;

      Task_Queue_Enqueue (Target, Entry_Idx, Node);
      if Self /= 0 and then Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
         Removed := Task_Queue_Remove (Target, Entry_Idx, Node);
         Pir_Os_Mutex_Unlock (Mtx);
         Clear_Self_Cur_Call (Self);
         Free_Addr (Node);
         Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
      end if;

      Pir_Os_Cond_Broadcast (Cv);

      -- Timed wait while still queued (not yet accepted)
      while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED loop
         if Ada_Pir_Load_I32 (Target + TCB_OFF_STATE) >= 2 then
            Removed := Task_Queue_Remove (Target, Entry_Idx, Node);
            Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ABORTED);
            exit;
         end if;
         Now := Pir_Os_Clock_Mono_Ns;
         Rem_Ns := Deadline - Now;
         if Rem_Ns <= 0 then
            Removed := Task_Queue_Remove (Target, Entry_Idx, Node);
            Pir_Os_Mutex_Unlock (Mtx);
            Clear_Self_Cur_Call (Self);
            Free_Addr (Node);
            return 0;
         end if;
         Rc := Pir_Os_Cond_Timedwait_Ns (Cv, Mtx, Rem_Ns);
         if Rc = PIR_ERR_TIMEDOUT
           and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED
           and then Pir_Os_Clock_Mono_Ns >= Deadline
         then
            Removed := Task_Queue_Remove (Target, Entry_Idx, Node);
            Pir_Os_Mutex_Unlock (Mtx);
            Clear_Self_Cur_Call (Self);
            Free_Addr (Node);
            return 0;
         end if;
      end loop;

      -- Accepted just in time: wait until rendezvous finishes
      while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_ACCEPTED loop
         if Ada_Pir_Load_I32 (Target + TCB_OFF_STATE) >= 2 then
            Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ABORTED);
            exit;
         end if;
         Pir_Os_Cond_Wait (Cv, Mtx);
      end loop;

      St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
      if St = CALL_DONE_EXC then
         declare
            Scratch : constant Long_Integer := Get_Tls_Exc_Scratch;
         begin
            Ada_Pir_Memcpy (Scratch, Node + CN_OFF_EXC, EXC_OCC_SIZE);
            Pir_Os_Mutex_Unlock (Mtx);
            Clear_Self_Cur_Call (Self);
            Free_Addr (Node);
            Ada_Pir_Raise_Occ (Scratch);
         end;
      elsif St = CALL_ABORTED then
         Pir_Os_Mutex_Unlock (Mtx);
         Clear_Self_Cur_Call (Self);
         Free_Addr (Node);
         Ada_Pir_Raise_Id (EXC_TASKING_ERROR);
      elsif St = CALL_CANCELLED_ABORT then
         Pir_Os_Mutex_Unlock (Mtx);
         Clear_Self_Cur_Call (Self);
         Free_Addr (Node);
         Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
      elsif St = CALL_REQUEUED then
         declare
            N_Kind : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
            N_Tgt  : constant Long_Integer := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
            N_Idx  : constant Integer := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
         begin
            Pir_Os_Mutex_Unlock (Mtx);
            Clear_Self_Cur_Call (Self);
            Free_Addr (Node);
            Do_Call_Loop (N_Kind, N_Tgt, N_Idx, Params);
            return 1;
         end;
      else
         Pir_Os_Mutex_Unlock (Mtx);
         Clear_Self_Cur_Call (Self);
         Free_Addr (Node);
         return 1;
      end if;
      return 1;
   end Entry_Call_Timed;

   function Accept_Begin (Self : Long_Integer; Entry_Idx : Integer; Params_Out : Long_Integer) return Long_Integer is
      Mtx    : constant Long_Integer := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Cv     : constant Long_Integer := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
      Node   : Long_Integer;
      F      : Long_Integer;
      Now    : Long_Integer;
      DL     : Long_Integer;
      Has_DL : Boolean;
      Min_DL : Long_Integer;
      Hit    : Boolean;
      Rc     : Integer;
      pragma Unreferenced (Rc);
   begin
      Pir_Os_Mutex_Lock (Mtx);
      loop
         Hit    := (Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0);
         Has_DL := False;
         Min_DL := 0;
         if not Hit then
            F := Ada_Pir_Tls_Get (TLS_ATC_TOP);
            if F /= 0 then
               Now := Pir_Os_Clock_Mono_Ns;
               while F /= 0 loop
                  if Atomic_Load_I32 (F + ATC_OFF_TRIGGERED) /= 0 then
                     Hit := True;
                     exit;
                  elsif Ada_Pir_Load_I32 (F + ATC_OFF_KIND) = 0 then
                     DL := Ada_Pir_Load_I64 (F + ATC_OFF_DEADLINE);
                     if Now >= DL then
                        Atomic_Store_I32 (F + ATC_OFF_TRIGGERED, 1);
                        Hit := True;
                        exit;
                     elsif not Has_DL or else DL < Min_DL then
                        Has_DL := True;
                        Min_DL := DL;
                     end if;
                  end if;
                  F := Ada_Pir_Load_I64 (F + ATC_OFF_PREV);
               end loop;
            end if;
         end if;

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
            Rc := Pir_Os_Cond_Timedwait_Ns (Cv, Mtx, Min_DL - Pir_Os_Clock_Mono_Ns);
         else
            Pir_Os_Cond_Wait (Cv, Mtx);
         end if;
      end loop;
   end Accept_Begin;

   procedure Accept_End (Self : Long_Integer; Call_Ptr : Long_Integer; Raised_Exc : Long_Integer) is
      Mtx : Long_Integer;
      Cv  : Long_Integer;
   begin
      if Self = 0 or else Call_Ptr = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (Mtx);
      if Raised_Exc /= 0 then
         Ada_Pir_Memcpy (Call_Ptr + CN_OFF_EXC, Raised_Exc, EXC_OCC_SIZE);
         Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_DONE, CALL_DONE_EXC);
      else
         Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_DONE, CALL_DONE_OK);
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
      Mtx : Long_Integer;
      Cv  : Long_Integer;
   begin
      if Self = 0 or else Call_Ptr = 0 then
         return;
      end if;
      Mtx := Ada_Pir_Load_I64 (Self + TCB_OFF_MTX);
      Cv  := Ada_Pir_Load_I64 (Self + TCB_OFF_CV);
      Pir_Os_Mutex_Lock (Mtx);
      Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_REQ_KIND, Target_Kind);
      Ada_Pir_Store_I64 (Call_Ptr + CN_OFF_REQ_TARGET, Target_Handle);
      Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_REQ_IDX, Target_Idx);
      Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_REQ_ABORT, With_Abort);
      Ada_Pir_Store_I32 (Call_Ptr + CN_OFF_DONE, CALL_REQUEUED);
      Pir_Os_Cond_Broadcast (Cv);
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
         -- Check abort first
         if Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
            Need_Dec := (Ada_Pir_Load_I32 (Self + TCB_OFF_AT_TERM) /= 0);
            Ada_Pir_Store_I32 (Self + TCB_OFF_AT_TERM, 0);
            Clear_Open_Entries (Self);
            Pir_Os_Mutex_Unlock (Mtx);
            if Need_Dec and then Master /= 0 then
               declare
                  MMtx : constant Long_Integer := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
                  MCv  : constant Long_Integer := Ada_Pir_Load_I64 (Master + MST_OFF_CV);
                  TW   : Integer;
               begin
                  Pir_Os_Mutex_Lock (MMtx);
                  TW := Ada_Pir_Load_I32 (Master + MST_OFF_TERM_WAIT);
                  if TW > 0 then
                     Ada_Pir_Store_I32 (Master + MST_OFF_TERM_WAIT, TW - 1);
                  end if;
                  Pir_Os_Cond_Broadcast (MCv);
                  Pir_Os_Mutex_Unlock (MMtx);
               end;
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
                  if Need_Dec and then Master /= 0 then
                     declare
                        MMtx : constant Long_Integer := Ada_Pir_Load_I64 (Master + MST_OFF_MTX);
                        MCv  : constant Long_Integer := Ada_Pir_Load_I64 (Master + MST_OFF_CV);
                        TW   : Integer;
                     begin
                        Pir_Os_Mutex_Lock (MMtx);
                        TW := Ada_Pir_Load_I32 (Master + MST_OFF_TERM_WAIT);
                        if TW > 0 then
                           Ada_Pir_Store_I32 (Master + MST_OFF_TERM_WAIT, TW - 1);
                        end if;
                        Pir_Os_Cond_Broadcast (MCv);
                        Pir_Os_Mutex_Unlock (MMtx);
                     end;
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
            Rc := Pir_Os_Cond_Timedwait_Ns (Cv, Mtx, Deadline - Now);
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
               end;
               Pir_Os_Mutex_Lock (Mtx);
            else
               Pir_Os_Cond_Wait (Cv, Mtx);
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
   -- Directly queues a Call_Node so Atc_Leave can cancel it cleanly without hanging.
   procedure Atc_Entry_Worker (Atc : Long_Integer) is
      Wake_Mtx : constant Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_WAKE_MTX);
      Wake_Cv  : constant Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_WAKE_CV);
      Cur_Kind : Integer := Ada_Pir_Load_I32 (Atc + ATC_OFF_TGT_KIND);
      Cur_Tgt  : Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_TARGET);
      Cur_Idx  : Integer := Ada_Pir_Load_I32 (Atc + ATC_OFF_ENTRY_IDX);
      Pkt      : constant Long_Integer := Ada_Pir_Load_I64 (Atc + ATC_OFF_PKT);
      Accepted : Boolean := False;
      Done     : Boolean := False;
      Removed  : Boolean;
      pragma Unreferenced (Removed);
   begin
      while not Done loop
         if Cur_Tgt = 0 then
            Done := True;
            exit;
         end if;

         if Cur_Kind = 0 then
            declare
               TMtx : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + TCB_OFF_MTX);
               TCv  : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + TCB_OFF_CV);
               Node : Long_Integer;
               St   : Integer;
            begin
               Pir_Os_Mutex_Lock (TMtx);
               if not Accepted and then Atomic_Load_I32 (Atc + ATC_OFF_CANCELLED) /= 0 then
                  Pir_Os_Mutex_Unlock (TMtx);
                  return;
               end if;
               if Ada_Pir_Load_I32 (Cur_Tgt + TCB_OFF_STATE) >= 2
                 or else Atomic_Load_I32 (Cur_Tgt + TCB_OFF_ABNORMAL) /= 0
               then
                  Pir_Os_Mutex_Unlock (TMtx);
                  Done := True;
                  exit;
               end if;

               Node := Alloc_Call_Node (Pkt);
               Task_Queue_Enqueue (Cur_Tgt, Cur_Idx, Node);
               Pir_Os_Cond_Broadcast (TCv);

               while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
                  if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED
                    and then not Accepted
                    and then Atomic_Load_I32 (Atc + ATC_OFF_CANCELLED) /= 0
                  then
                     Removed := Task_Queue_Remove (Cur_Tgt, Cur_Idx, Node);
                     Pir_Os_Mutex_Unlock (TMtx);
                     Free_Addr (Node);
                     return;
                  end if;
                  if Ada_Pir_Load_I32 (Cur_Tgt + TCB_OFF_STATE) >= 2
                    and then Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED
                  then
                     if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED then
                        Removed := Task_Queue_Remove (Cur_Tgt, Cur_Idx, Node);
                     end if;
                     Ada_Pir_Store_I32 (Node + CN_OFF_DONE, CALL_ABORTED);
                     exit;
                  end if;
                  Pir_Os_Cond_Wait (TCv, TMtx);
               end loop;

               Accepted := True;
               St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
               if St = CALL_REQUEUED then
                  Cur_Kind := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
                  Cur_Tgt  := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
                  Cur_Idx  := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
                  Ada_Pir_Store_I64 (Atc + ATC_OFF_TARGET, Cur_Tgt);
                  Pir_Os_Mutex_Unlock (TMtx);
                  Free_Addr (Node);
               else
                  Pir_Os_Mutex_Unlock (TMtx);
                  Free_Addr (Node);
                  Done := True;
               end if;
            end;
         else
            declare
               PMtx  : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_MTX);
               PCv   : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_CV);
               Obj   : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_OBJ);
               BTbl  : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_BTBL);
               BodyT : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_BODYT);
               QC    : constant Long_Integer := Ada_Pir_Load_I64 (Cur_Tgt + PROT_OFF_QC);
               BFn   : Long_Integer;
               EFn   : Long_Integer;
               Exc_B : Long_Integer;
               Node  : Long_Integer;
               Rc    : Integer;
               St    : Integer;
               Do_Queue : Boolean := False;
               Q_Idx    : Integer := Cur_Idx;
            begin
               Pir_Os_Mutex_Lock (PMtx);
               if not Accepted and then Atomic_Load_I32 (Atc + ATC_OFF_CANCELLED) /= 0 then
                  Pir_Os_Mutex_Unlock (PMtx);
                  return;
               end if;
               BFn := Ada_Pir_Load_I64 (BTbl + Long_Integer (Cur_Idx) * 8);
               if Ada_Pir_Load_I32 (QC + Long_Integer (Cur_Idx) * 4) = 0
                 and then (BFn = 0 or else Ada_Pir_Call_Prot_Barrier_Idx (BFn, Obj, Cur_Idx) /= 0)
               then
                  Accepted := True;
                  Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                  EFn := Ada_Pir_Load_I64 (BodyT + Long_Integer (Cur_Idx) * 8);
                  Rc := 0;
                  Exc_B := Alloc_Addr (EXC_OCC_SIZE);
                  if EFn /= 0 then
                     Rc := Ada_Pir_Call_Prot_Entry_Idx (EFn, Obj, Pkt, Cur_Idx, Exc_B);
                  end if;
                  Free_Addr (Exc_B);
                  if Rc /= 0 then
                     Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                     Service_Prot_Queues (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (PMtx);
                     Done := True;
                  elsif Ada_Pir_Tls_Get (TLS_REQ_ACTIVE) /= 0 then
                     declare
                        T_Kind : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_KIND));
                        T_Tgt  : constant Long_Integer := Ada_Pir_Tls_Get (TLS_REQ_TARGET);
                        T_Idx  : constant Integer := Integer (Ada_Pir_Tls_Get (TLS_REQ_IDX));
                     begin
                        Ada_Pir_Tls_Set (TLS_REQ_ACTIVE, 0);
                        if T_Kind = 1 and then T_Tgt = Cur_Tgt then
                           Do_Queue := True;
                           Q_Idx := T_Idx;
                        else
                           Service_Prot_Queues (Cur_Tgt);
                           Pir_Os_Mutex_Unlock (PMtx);
                           Cur_Kind := T_Kind;
                           Cur_Tgt  := T_Tgt;
                           Cur_Idx  := T_Idx;
                           Ada_Pir_Store_I64 (Atc + ATC_OFF_TARGET, Cur_Tgt);
                        end if;
                     end;
                  else
                     Service_Prot_Queues (Cur_Tgt);
                     Pir_Os_Mutex_Unlock (PMtx);
                     Done := True;
                  end if;
               else
                  Do_Queue := True;
                  Q_Idx := Cur_Idx;
               end if;

               if Do_Queue then
                  Node := Alloc_Call_Node (Pkt);
                  Enqueue_Prot_Node (Cur_Tgt, Q_Idx, Node);
                  Service_Prot_Queues (Cur_Tgt);
                  while Ada_Pir_Load_I32 (Node + CN_OFF_DONE) <= CALL_ACCEPTED loop
                     if Ada_Pir_Load_I32 (Node + CN_OFF_DONE) = CALL_QUEUED
                       and then not Accepted
                       and then Atomic_Load_I32 (Atc + ATC_OFF_CANCELLED) /= 0
                     then
                        Removed := Remove_Prot_Node (Cur_Tgt, Q_Idx, Node);
                        Pir_Os_Mutex_Unlock (PMtx);
                        Free_Addr (Node);
                        return;
                     end if;
                     Pir_Os_Cond_Wait (PCv, PMtx);
                  end loop;
                  Accepted := True;
                  St := Ada_Pir_Load_I32 (Node + CN_OFF_DONE);
                  if St = CALL_REQUEUED then
                     Cur_Kind := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_KIND);
                     Cur_Tgt  := Ada_Pir_Load_I64 (Node + CN_OFF_REQ_TARGET);
                     Cur_Idx  := Ada_Pir_Load_I32 (Node + CN_OFF_REQ_IDX);
                     Ada_Pir_Store_I64 (Atc + ATC_OFF_TARGET, Cur_Tgt);
                     Pir_Os_Mutex_Unlock (PMtx);
                     Free_Addr (Node);
                  else
                     Pir_Os_Mutex_Unlock (PMtx);
                     Free_Addr (Node);
                     Done := True;
                  end if;
               end if;
            end;
         end if;
      end loop;

      -- Triggered! Wake owner thread immediately
      Pir_Os_Mutex_Lock (Wake_Mtx);
      Atomic_Store_I32 (Atc + ATC_OFF_TRIGGERED, 1);
      Pir_Os_Cond_Broadcast (Wake_Cv);
      Pir_Os_Mutex_Unlock (Wake_Mtx);
   end Atc_Entry_Worker;

   procedure Task_Trampoline (Arg : Long_Integer);
   pragma Export (C, Task_Trampoline, "__ada95_task_trampoline");

   procedure Task_Trampoline (Arg : Long_Integer) is
      Fn  : constant Long_Integer := Ada_Pir_Load_I64 (Arg + TCB_OFF_BODY_FN);
      Env : constant Long_Integer := Ada_Pir_Load_I64 (Arg + TCB_OFF_ENV);
   begin
      if Fn = 0 and then Env = ATC_MAGIC then
         Atc_Entry_Worker (Arg);
         return;
      end if;
      Ada_Pir_Tls_Set (TLS_CURRENT_TASK, Arg);
      Ada_Pir_Call_Task_Body (Fn, Env, Arg);
      Task_Completed (Arg);
   end Task_Trampoline;

   procedure Atc_Check is
      Self : constant Long_Integer := Ada_Pir_Tls_Get (TLS_CURRENT_TASK);
      F    : Long_Integer;
      Now  : Long_Integer;
      Hit  : Boolean := False;
   begin
      if Self /= 0 and then Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
         Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
      end if;
      F := Ada_Pir_Tls_Get (TLS_ATC_TOP);
      if F = 0 then
         return;
      end if;
      Now := Pir_Os_Clock_Mono_Ns;
      while F /= 0 loop
         if Atomic_Load_I32 (F + ATC_OFF_TRIGGERED) /= 0 then
            Hit := True;
            exit;
         elsif Ada_Pir_Load_I32 (F + ATC_OFF_KIND) = 0 then
            if Now >= Ada_Pir_Load_I64 (F + ATC_OFF_DEADLINE) then
               Atomic_Store_I32 (F + ATC_OFF_TRIGGERED, 1);
               Hit := True;
               exit;
            end if;
         end if;
         F := Ada_Pir_Load_I64 (F + ATC_OFF_PREV);
      end loop;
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
      F        : Long_Integer;
      DL       : Long_Integer;
      Hit      : Boolean;
      Rc       : Integer;
      pragma Unreferenced (Rc);
   begin
      Pir_Os_Mutex_Lock (Mtx);
      loop
         Now := Pir_Os_Clock_Mono_Ns;
         Hit := False;
         Target := Deadline_Ns;

         if Self /= 0 and then Atomic_Load_I32 (Self + TCB_OFF_ABNORMAL) /= 0 then
            Hit := True;
         end if;

         if not Hit then
            F := Ada_Pir_Tls_Get (TLS_ATC_TOP);
            while F /= 0 loop
               if Atomic_Load_I32 (F + ATC_OFF_TRIGGERED) /= 0 then
                  Hit := True;
                  exit;
               elsif Ada_Pir_Load_I32 (F + ATC_OFF_KIND) = 0 then
                  DL := Ada_Pir_Load_I64 (F + ATC_OFF_DEADLINE);
                  if Now >= DL then
                     Atomic_Store_I32 (F + ATC_OFF_TRIGGERED, 1);
                     Hit := True;
                     exit;
                  elsif DL < Target then
                     Target := DL;
                  end if;
               end if;
               F := Ada_Pir_Load_I64 (F + ATC_OFF_PREV);
            end loop;
         end if;

         if Hit then
            Pir_Os_Mutex_Unlock (Mtx);
            Ada_Pir_Raise_Id (EXC_ABORT_SIGNAL);
         end if;

         if Now >= Deadline_Ns then
            Pir_Os_Mutex_Unlock (Mtx);
            return;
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

   function Atc_Delay_Enter (Dur_Ns : Long_Integer) return Long_Integer is
      Wake_Rec : constant Long_Integer := Get_Thread_Wake_Rec;
      Atc      : constant Long_Integer := Alloc_Addr (ATC_SIZE);
      Now      : constant Long_Integer := Pir_Os_Clock_Mono_Ns;
   begin
      Ada_Pir_Memset (Atc, 0, ATC_SIZE);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_WAKE_MTX, Ada_Pir_Load_I64 (Wake_Rec));
      Ada_Pir_Store_I64 (Atc + ATC_OFF_WAKE_CV,  Ada_Pir_Load_I64 (Wake_Rec + 8));
      Ada_Pir_Store_I64 (Atc + ATC_OFF_ZERO_FN,  0);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_MAGIC,    ATC_MAGIC);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_PREV,     Ada_Pir_Tls_Get (TLS_ATC_TOP));
      Ada_Pir_Store_I32 (Atc + ATC_OFF_KIND,     0);
      if Dur_Ns <= 0 then
         Ada_Pir_Store_I64 (Atc + ATC_OFF_DEADLINE, Now);
         Atomic_Store_I32 (Atc + ATC_OFF_TRIGGERED, 1);
      else
         Ada_Pir_Store_I64 (Atc + ATC_OFF_DEADLINE, Now + Dur_Ns);
         Atomic_Store_I32 (Atc + ATC_OFF_TRIGGERED, 0);
      end if;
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
      Atc      : constant Long_Integer := Alloc_Addr (ATC_SIZE);
      Thr      : Long_Integer;
   begin
      Ada_Pir_Memset (Atc, 0, ATC_SIZE);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_WAKE_MTX,  Ada_Pir_Load_I64 (Wake_Rec));
      Ada_Pir_Store_I64 (Atc + ATC_OFF_WAKE_CV,   Ada_Pir_Load_I64 (Wake_Rec + 8));
      Ada_Pir_Store_I64 (Atc + ATC_OFF_ZERO_FN,   0);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_MAGIC,     ATC_MAGIC);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_PREV,      Ada_Pir_Tls_Get (TLS_ATC_TOP));
      Ada_Pir_Store_I32 (Atc + ATC_OFF_KIND,      1);
      Ada_Pir_Store_I32 (Atc + ATC_OFF_TGT_KIND,  Target_Kind);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_TARGET,    Target);
      Ada_Pir_Store_I32 (Atc + ATC_OFF_ENTRY_IDX, Entry_Idx);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_PKT,       Pkt);
      Ada_Pir_Tls_Set (TLS_ATC_TOP, Atc);

      Thr := Pir_Os_Thread_Spawn (Ada_Pir_Task_Trampoline_Addr, Atc, 0, 0);
      Ada_Pir_Store_I64 (Atc + ATC_OFF_THREAD, Thr);
      return Atc;
   end Atc_Entry_Enter;

   function Atc_Leave (Atc : Long_Integer) return Integer is
      Prev : Long_Integer;
      Kind : Integer;
      Tgt  : Long_Integer;
      Thr  : Long_Integer;
      Trig : Integer;
      Rc   : Integer;
      pragma Unreferenced (Rc);
   begin
      if Atc = 0 then
         return 0;
      end if;
      Prev := Ada_Pir_Load_I64 (Atc + ATC_OFF_PREV);
      Ada_Pir_Tls_Set (TLS_ATC_TOP, Prev);

      Kind := Ada_Pir_Load_I32 (Atc + ATC_OFF_KIND);
      if Kind = 1 then
         Atomic_Store_I32 (Atc + ATC_OFF_CANCELLED, 1);
         Tgt := Ada_Pir_Load_I64 (Atc + ATC_OFF_TARGET);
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
         end if;
         Thr := Ada_Pir_Load_I64 (Atc + ATC_OFF_THREAD);
         if Thr /= 0 then
            Rc := Pir_Os_Thread_Join (Thr);
         end if;
      end if;

      Trig := Atomic_Load_I32 (Atc + ATC_OFF_TRIGGERED);
      Free_Addr (Atc);
      if Trig /= 0 then
         return 1;
      end if;
      return 0;
   end Atc_Leave;

end Ada95_Rt_Conc;
