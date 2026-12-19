(* Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded Modula-2 (PIM4) MCU Kernel:
 *   RTOS Priority Scheduler + BITSET CFG Dataflow Liveness Engine
 *   Exercises RECORDs, ARRAYs, BITSET ops (INCL, EXCL, IN, union, diff, inter),
 *   CASE dispatch, VAR parameters, fixed-point loops, and range checks. *)
IMPLEMENTATION MODULE EmbM2;

  CONST
    NTASK = 16;
    NBLK  = 24;

  TYPE
    TaskState = (StReady, StRun, StWait, StDone);

    TCB = RECORD
      state:   TaskState;
      prio:    INTEGER;
      budget:  INTEGER;
      elapsed: INTEGER;
      waitEvt: BITSET;
      postEvt: BITSET;
    END;

    CfgBlock = RECORD
      useSet, defSet, liveIn, liveOut: BITSET;
      succ0, succ1: INTEGER;
    END;

  VAR
    tasks: ARRAY [0..NTASK-1] OF TCB;
    cfg:   ARRAY [0..NBLK-1] OF CfgBlock;
    s1, s2: LONGINT;

  PROCEDURE Mix(v: LONGINT);
    VAR m: LONGINT;
  BEGIN
    m := v MOD 65521D;
    s1 := (s1 + m) MOD 65521D;
    s2 := (s2 + s1) MOD 32749D;
  END Mix;

  PROCEDURE InitTasks(seed: LONGINT);
    VAR i: INTEGER; e1, e2: CARDINAL;
  BEGIN
    FOR i := 0 TO NTASK - 1 DO
      seed := (seed * 16807D + 12345D) MOD 65521D;
      tasks[i].prio    := INTEGER(seed MOD 8D);
      tasks[i].budget  := 2 + INTEGER((seed DIV 8D) MOD 5D);
      tasks[i].elapsed := 0;
      tasks[i].waitEvt := {};
      tasks[i].postEvt := {};
      e1 := VAL(CARDINAL, seed MOD 16D);
      e2 := VAL(CARDINAL, (seed DIV 16D) MOD 16D);
      INCL(tasks[i].postEvt, e2);
      IF (i MOD 3 = 0) THEN
        tasks[i].state := StWait;
        INCL(tasks[i].waitEvt, e1);
      ELSE
        tasks[i].state := StReady;
      END;
    END;
  END InitTasks;

  PROCEDURE PickHighest(readyMask: BITSET): INTEGER;
    VAR i, best, bestPrio: INTEGER;
  BEGIN
    best := -1;
    bestPrio := -1;
    FOR i := 0 TO NTASK - 1 DO
      IF VAL(CARDINAL, i) IN readyMask THEN
        IF tasks[i].prio > bestPrio THEN
          bestPrio := tasks[i].prio;
          best := i;
        END;
      END;
    END;
    RETURN best;
  END PickHighest;

  PROCEDURE StepScheduler(VAR readyMask, pendingEvt: BITSET; tick: INTEGER);
    VAR i, cur: INTEGER;
  BEGIN
    (* Wake waiting tasks whose awaited events are pending *)
    FOR i := 0 TO NTASK - 1 DO
      IF (tasks[i].state = StWait) AND ((tasks[i].waitEvt * pendingEvt) # {}) THEN
        tasks[i].state := StReady;
        INCL(readyMask, VAL(CARDINAL, i));
        pendingEvt := pendingEvt - tasks[i].waitEvt;
      END;
    END;

    cur := PickHighest(readyMask);
    IF cur < 0 THEN
      (* Re-arm all done/waiting tasks on idle tick *)
      FOR i := 0 TO NTASK - 1 DO
        IF tasks[i].state = StDone THEN
          tasks[i].state := StReady;
          tasks[i].budget := 2 + ((i + tick) MOD 4);
          INCL(readyMask, VAL(CARDINAL, i));
        END;
      END;
      RETURN;
    END;

    tasks[cur].state := StRun;
    INC(tasks[cur].elapsed);
    DEC(tasks[cur].budget);
    pendingEvt := pendingEvt + tasks[cur].postEvt;

    CASE tasks[cur].budget OF
      0:
        tasks[cur].state := StDone;
        EXCL(readyMask, VAL(CARDINAL, cur));
    | 1:
        tasks[cur].state := StWait;
        EXCL(readyMask, VAL(CARDINAL, cur));
    ELSE
      tasks[cur].state := StReady;
    END;

    Mix(LONG(cur) * 31D + LONG(tasks[cur].elapsed) * 7D + LONG(tick));
  END StepScheduler;

  PROCEDURE RunDataflow(seed: LONGINT);
    VAR i, b, iters: INTEGER;
        bit: CARDINAL;
        changed: BOOLEAN;
        newIn, newOut: BITSET;
  BEGIN
    FOR i := 0 TO NBLK - 1 DO
      cfg[i].useSet  := {};
      cfg[i].defSet  := {};
      cfg[i].liveIn  := {};
      cfg[i].liveOut := {};
      FOR b := 0 TO 2 DO
        seed := (seed * 16807D + 97D) MOD 65521D;
        INCL(cfg[i].useSet, VAL(CARDINAL, seed MOD 16D));
        seed := (seed * 16807D + 53D) MOD 65521D;
        INCL(cfg[i].defSet, VAL(CARDINAL, seed MOD 16D));
      END;
      IF i < NBLK - 1 THEN cfg[i].succ0 := i + 1 ELSE cfg[i].succ0 := -1 END;
      IF (i >= 4) AND (i MOD 5 = 0) THEN
        cfg[i].succ1 := i - 4;
      ELSIF (i + 3 < NBLK) AND (i MOD 4 = 0) THEN
        cfg[i].succ1 := i + 3;
      ELSE
        cfg[i].succ1 := -1;
      END;
    END;

    iters := 0;
    REPEAT
      changed := FALSE;
      INC(iters);
      FOR b := NBLK - 1 TO 0 BY -1 DO
        newOut := {};
        IF cfg[b].succ0 >= 0 THEN newOut := newOut + cfg[cfg[b].succ0].liveIn END;
        IF cfg[b].succ1 >= 0 THEN newOut := newOut + cfg[cfg[b].succ1].liveIn END;
        newIn := cfg[b].useSet + (newOut - cfg[b].defSet);
        IF (newIn # cfg[b].liveIn) OR (newOut # cfg[b].liveOut) THEN
          cfg[b].liveIn  := newIn;
          cfg[b].liveOut := newOut;
          changed := TRUE;
        END;
      END;
    UNTIL (NOT changed) OR (iters >= 16);

    FOR b := 0 TO NBLK - 1 DO
      FOR bit := 0 TO 15 DO
        IF bit IN cfg[b].liveIn THEN
          Mix(LONG(b) * 19D + LONG(INTEGER(bit)) + 1D);
        END;
      END;
    END;
    Mix(LONG(iters));
  END RunDataflow;

  PROCEDURE EmbRun(): LONGINT;
    VAR readyMask, pendingEvt: BITSET;
        i, tick, rep: INTEGER;
  BEGIN
    s1 := 1D;
    s2 := 0D;

    InitTasks(4242D);
    readyMask  := {};
    pendingEvt := {0, 3, 7};
    FOR i := 0 TO NTASK - 1 DO
      IF tasks[i].state = StReady THEN
        INCL(readyMask, VAL(CARDINAL, i));
      END;
    END;

    FOR tick := 1 TO 64 DO
      StepScheduler(readyMask, pendingEvt, tick);
    END;

    FOR i := 0 TO NTASK - 1 DO
      Mix(LONG(tasks[i].elapsed) * 13D + LONG(tasks[i].budget) + LONG(i));
    END;

    FOR rep := 1 TO 6 DO
      RunDataflow(LONG(rep) * 313D + 17D);
    END;

    RETURN s2 * 65536D + s1;
  END EmbRun;

END EmbM2.
