IMPLEMENTATION MODULE M2CA; (* HS 19.4.85 / 10.6.86 / 29.2.92; WH 9.5.85 *)
                            (* PIR v1.0.0 refactoring, 2026              *)

  FROM M2DA IMPORT
       ObjPtr, StrPtr, ParPtr, ObjClass, StrForm,
       PtrSize, TypeAlign, MinDouble,
       notyp, undftyp, booltyp, chartyp, inttyp, bitstyp, dbltyp,
       lwordtyp, realtyp, lrltyp, proctyp, stringtyp, addrtyp,
       bytetyp, wordtyp, mainmod;
  FROM M2SA IMPORT Mark;
  FROM M2HA IMPORT
       ItemMode, Item, curLev,
       LongVal, SignedT, SimpleT, RealT,
       SetConInt, SetLocVar,
       EmitAddr, LoadVal, LoadI32, EmitCast,
       Move, MoveBlock, GetHighI32, CheckRange,
       EmitStaticLink, EmitDirectCall, EmitIndirectCall,
       EmitReturn, EmitCondJump, EmitCondJumpBack, EmitJump;
  FROM M2LA IMPORT
       blockTerm, NewReg, NewLabel, AllocFrame,
       AllocChar, EnsureExtInit, BeginInitFunc,
       EnsureOpenBlock, EmitLabelDef, EndFunc,
       GetLocalInitCount, GetLocalInit,
       ECh, EStr, EId, EInt, ELong, EReg, ELbl, ELn, EModInitSym;

  CONST MaxCallDepth = 32;
        MaxCallArgs  = 32;

  TYPE CallFrame = RECORD
                     isIndirect: BOOLEAN;
                     procObj:    ObjPtr;
                     fnReg:      LONGINT;
                     fnTyp:      StrPtr;
                     args:       ARRAY [0..MaxCallArgs-1] OF LONGINT;
                     nArgs:      INTEGER;
                   END;

  VAR callStack: ARRAY [0..MaxCallDepth-1] OF CallFrame;
      callTop:   INTEGER;

  PROCEDURE err(n: INTEGER);
  BEGIN Mark(n)
  END err;

  PROCEDURE SRTest(VAR x: Item);
  BEGIN
    WHILE (x.typ # NIL) & (x.typ^.form = Range) DO
      x.typ := x.typ^.RBaseTyp
    END;
  END SRTest;

  PROCEDURE GenAssign(VAR x, y: Item);
    VAR f, g: StrForm;
        xp, yp: ParPtr;
        s, sadr: INTEGER;
        Min, Max: INTEGER;
        xt: StrPtr;
  BEGIN
    IF x.mode # varMd THEN err(134); RETURN END;
    SRTest(y);
    f := x.typ^.form;
    g := y.typ^.form;
    xt := x.typ;
    IF f = Range THEN
      Min := x.typ^.min; Max := x.typ^.max;
      IF y.mode = conMd THEN
        IF (LongVal(y) < LONG(Min)) OR (LongVal(y) > LONG(Max)) THEN
          err(138)
        END
      ELSE
        CheckRange(y, Min, Max);
      END;
      x.typ := x.typ^.RBaseTyp;
      f := x.typ^.form;
    END;

    CASE f OF
      Undef:    err(133)
    | Byte:     IF y.typ^.size = 1 THEN Move(y, x) ELSE err(133) END
    | Bool:     IF g = Bool THEN Move(y, x) ELSE err(133) END
    | Char:     IF (g = Char) OR (g = Byte) THEN Move(y, x) ELSE err(133) END
    | Int:      IF g = Int THEN Move(y, x) ELSE err(133) END
    | Enum:     IF x.typ = y.typ THEN Move(y, x) ELSE err(133) END
    | Word:     IF y.typ^.size = 2 THEN Move(y, x) ELSE err(133) END
    | LWord:    IF (g = LWord) OR (g = Double) OR (g = Int) THEN Move(y, x)
                ELSE err(133) END
    | Double:   IF (g = Double) OR (g = Int) THEN Move(y, x) ELSE err(133) END
    | Real:     IF g = Real THEN Move(y, x) ELSE err(133) END
    | LongReal: IF (g = LongReal) OR (g = Real) THEN Move(y, x) ELSE err(133) END
    | Addr:     IF (g = Addr) OR (g = Pointer) OR (g = LWord) OR
                   (g = Double) OR (g = Int) THEN
                  Move(y, x)
                ELSE err(133) END
    | Pointer:  IF (x.typ = y.typ) OR (g = Addr) THEN Move(y, x) ELSE err(133) END
    | Set:      IF x.typ = y.typ THEN Move(y, x) ELSE err(133) END
    | Opaque:   IF (x.typ = y.typ) OR (g = Addr) THEN Move(y, x) ELSE err(133) END
    | Record:   IF x.typ = y.typ THEN
                  MoveBlock(y, x, x.typ^.size, FALSE)
                ELSE err(133) END
    | ProcTyp:  IF y.mode = procMd THEN
                  IF y.proc^.pd^.lev # 0 THEN err(127)
                  ELSIF x.typ^.resTyp # y.proc^.typ THEN err(128)
                  ELSE
                    xp := x.typ^.firstPar; yp := y.proc^.firstParam;
                    WHILE xp # NIL DO
                      IF yp # NIL THEN
                        IF (xp^.varpar # yp^.varpar) OR
                           ((xp^.typ # yp^.typ) &
                            ((xp^.typ^.form # Array) OR NOT xp^.typ^.dyn OR
                             (yp^.typ^.form # Array) OR NOT yp^.typ^.dyn OR
                             (xp^.typ^.ElemTyp # yp^.typ^.ElemTyp))) THEN
                          err(129)
                        END;
                        yp := yp^.next;
                      ELSE err(130) END;
                      xp := xp^.next;
                    END;
                    IF yp # NIL THEN err(131) END;
                    Move(y, x);
                  END;
                ELSIF (x.typ = y.typ) OR (g = Addr) THEN Move(y, x)
                ELSE err(133) END
    | Array:    s := x.typ^.size;
                IF (x.typ = y.typ) & NOT x.typ^.dyn THEN
                  MoveBlock(y, x, s, FALSE)
                ELSIF x.typ^.ElemTyp = chartyp THEN
                  IF x.typ^.dyn THEN err(143) END;
                  IF (x.typ^.IndexTyp # NIL) & (x.typ^.IndexTyp^.form = Range) THEN
                    s := x.typ^.IndexTyp^.max - x.typ^.IndexTyp^.min + 1;
                  END;
                  IF g = String THEN
                    IF y.val.D1 > s THEN err(146) END;
                    MoveBlock(y, x, s, TRUE);
                  ELSIF (g = Char) & (y.mode = conMd) THEN
                    AllocChar(y.val.Ch, sadr);
                    y.typ := stringtyp; y.val.D0 := sadr; y.val.D1 := 2;
                    IF s < 2 THEN err(146) END;
                    MoveBlock(y, x, s, TRUE);
                  ELSE err(133) END;
                ELSE err(133) END
    ELSE err(133)
    END;
    x.typ := xt;
  END GenAssign;

  (* ---- Control flow jump helpers ---- *)

  PROCEDURE GenFJ(VAR loc: INTEGER);
  BEGIN
    IF loc = 0 THEN loc := NewLabel() END;
    EmitJump(loc);
  END GenFJ;

  PROCEDURE GenCFJ(VAR x: Item; VAR loc: INTEGER);
  BEGIN
    IF x.typ # booltyp THEN err(135) END;
    loc := NewLabel();
    EmitCondJump(x, loc);
  END GenCFJ;

  PROCEDURE GenBJ(loc: INTEGER);
  BEGIN
    EmitJump(loc);
  END GenBJ;

  PROCEDURE GenCBJ(VAR x: Item; loc: INTEGER);
  BEGIN
    IF x.typ # booltyp THEN err(135) END;
    EmitCondJumpBack(x, loc);
  END GenCBJ;

  PROCEDURE FixLink(loc: INTEGER);
  BEGIN
    IF loc # 0 THEN EmitLabelDef(loc) END;
  END FixLink;

  PROCEDURE PlaceLabel(VAR loc: INTEGER);
  BEGIN
    IF loc = 0 THEN loc := NewLabel() END;
    EmitLabelDef(loc);
  END PlaceLabel;

  (* ---- Procedure calls ---- *)

  PROCEDURE PushArg(cid: INTEGER; r: LONGINT);
  BEGIN
    IF (cid >= 0) & (cid < MaxCallDepth) & (callStack[cid].nArgs < MaxCallArgs) THEN
      callStack[cid].args[callStack[cid].nArgs] := r;
      INC(callStack[cid].nArgs);
    END;
  END PushArg;

  PROCEDURE PrepCall(VAR x: Item; VAR fp: ParPtr; VAR callId: INTEGER);
    VAR fnR: LONGINT;
  BEGIN
    IF callTop >= MaxCallDepth THEN err(226); callId := 0; fp := NIL; RETURN END;
    callId := callTop;
    INC(callTop);
    callStack[callId].nArgs := 0;
    IF (x.mode = procMd) OR (x.mode = codMd) THEN
      callStack[callId].isIndirect := FALSE;
      callStack[callId].procObj := x.proc;
      callStack[callId].fnTyp := NIL;
      fp := x.proc^.firstParam;
    ELSIF (x.typ # NIL) & (x.typ^.form = ProcTyp) THEN
      fnR := LoadVal(x);
      callStack[callId].isIndirect := TRUE;
      callStack[callId].procObj := NIL;
      callStack[callId].fnReg := fnR;
      callStack[callId].fnTyp := x.typ;
      fp := x.typ^.firstPar;
    ELSE
      callStack[callId].isIndirect := FALSE;
      callStack[callId].procObj := NIL;
      callStack[callId].fnTyp := NIL;
      fp := NIL;
      err(136);
    END;
  END PrepCall;

  PROCEDURE PassOpenArray(VAR ap: Item; f: ParPtr; callId: INTEGER);
    VAR ptrR, hiR: LONGINT;
        hiVal, sadr, slot: INTEGER;
        tmp: Item;
  BEGIN
    EnsureOpenBlock;
    IF (ap.typ^.form = Array) & ap.typ^.dyn THEN
      ptrR := EmitAddr(ap);
      hiR := GetHighI32(ap);
      PushArg(callId, ptrR);
      PushArg(callId, hiR);
    ELSIF (ap.typ^.form = Array) & (ap.typ^.ElemTyp = f^.typ^.ElemTyp) THEN
      ptrR := EmitAddr(ap);
      IF (ap.typ^.IndexTyp # NIL) & (ap.typ^.IndexTyp^.form = Range) THEN
        hiVal := ap.typ^.IndexTyp^.max - ap.typ^.IndexTyp^.min;
      ELSIF (ap.typ^.IndexTyp # NIL) & (ap.typ^.IndexTyp^.form = Enum) THEN
        hiVal := ap.typ^.IndexTyp^.NofConst - 1;
      ELSE
        hiVal := 0;
      END;
      hiR := NewReg();
      EStr("    "); EReg(hiR); EStr(" = const.i32 "); EInt(hiVal); ELn;
      PushArg(callId, ptrR);
      PushArg(callId, hiR);
    ELSIF ((f^.typ^.ElemTyp = chartyp) OR (f^.typ^.ElemTyp = bytetyp)) &
          (ap.typ^.form = String) THEN
      ptrR := EmitAddr(ap);
      hiVal := ap.val.D1 - 1;
      IF hiVal < 0 THEN hiVal := 0 END;
      hiR := NewReg();
      EStr("    "); EReg(hiR); EStr(" = const.i32 "); EInt(hiVal); ELn;
      PushArg(callId, ptrR);
      PushArg(callId, hiR);
    ELSIF ((f^.typ^.ElemTyp = chartyp) OR (f^.typ^.ElemTyp = bytetyp)) &
          (ap.typ^.form = Char) & (ap.mode = conMd) THEN
      AllocChar(ap.val.Ch, sadr);
      ap.typ := stringtyp; ap.val.D0 := sadr; ap.val.D1 := 2;
      ptrR := EmitAddr(ap);
      hiR := NewReg();
      EStr("    "); EReg(hiR); EStr(" = const.i32 1"); ELn;
      PushArg(callId, ptrR);
      PushArg(callId, hiR);
    ELSIF f^.typ^.ElemTyp = bytetyp THEN
      (* ARRAY OF BYTE accepts any variable or value *)
      IF ap.mode = varMd THEN
        ptrR := EmitAddr(ap);
      ELSE
        slot := AllocFrame(ap.typ^.size, TypeAlign(ap.typ));
        SetLocVar(tmp, -1, slot, ap.typ, FALSE, FALSE);
        Move(ap, tmp);
        ptrR := EmitAddr(tmp);
      END;
      hiVal := ap.typ^.size - 1;
      IF hiVal < 0 THEN hiVal := 0 END;
      hiR := NewReg();
      EStr("    "); EReg(hiR); EStr(" = const.i32 "); EInt(hiVal); ELn;
      PushArg(callId, ptrR);
      PushArg(callId, hiR);
    ELSE
      err(133);
      ptrR := NewReg();
      EStr("    "); EReg(ptrR); EStr(" = const.ptr null"); ELn;
      hiR := NewReg();
      EStr("    "); EReg(hiR); EStr(" = const.i32 0"); ELn;
      PushArg(callId, ptrR);
      PushArg(callId, hiR);
    END;
  END PassOpenArray;

  PROCEDURE GenParam(VAR ap: Item; f: ParPtr; callId: INTEGER);
    VAR r: LONGINT;
        slot: INTEGER;
        tmp: Item;
        ft: StrPtr;
  BEGIN
    IF f = NIL THEN RETURN END;
    ft := f^.typ;
    IF (ft^.form = Array) & ft^.dyn THEN
      PassOpenArray(ap, f, callId);
      RETURN
    END;
    IF f^.varpar THEN
      IF ap.mode # varMd THEN
        err(137);
        r := NewReg();
        EnsureOpenBlock;
        EStr("    "); EReg(r); EStr(" = const.ptr null"); ELn;
        PushArg(callId, r);
        RETURN
      END;
      IF (ap.typ = ft) OR
         ((ft = wordtyp) & (ap.typ^.size = 2)) OR
         ((ft = bytetyp) & (ap.typ^.size = 1)) OR
         ((ft = addrtyp) & ((ap.typ^.form = Pointer) OR (ap.typ^.form = Addr))) OR
         ((ft^.form = Pointer) & (ap.typ = addrtyp)) THEN
        r := EmitAddr(ap);
        PushArg(callId, r);
      ELSE
        err(137);
        r := EmitAddr(ap);
        PushArg(callId, r);
      END;
    ELSIF (ft^.form = Array) OR (ft^.form = Record) THEN
      IF (ap.typ = ft) & (ap.mode = varMd) THEN
        r := EmitAddr(ap);
        PushArg(callId, r);
      ELSIF (ft^.form = Array) & (ft^.ElemTyp = chartyp) &
            ((ap.typ^.form = String) OR ((ap.typ^.form = Char) & (ap.mode = conMd))) THEN
        slot := AllocFrame(ft^.size, 1);
        SetLocVar(tmp, -1, slot, ft, FALSE, FALSE);
        GenAssign(tmp, ap);
        r := EmitAddr(tmp);
        PushArg(callId, r);
      ELSE
        err(133);
        r := NewReg();
        EnsureOpenBlock;
        EStr("    "); EReg(r); EStr(" = const.ptr null"); ELn;
        PushArg(callId, r);
      END;
    ELSE
      (* Scalar value parameter *)
      SRTest(ap);
      IF ft^.form = Range THEN
        IF ap.mode = conMd THEN
          IF (LongVal(ap) < LONG(ft^.min)) OR (LongVal(ap) > LONG(ft^.max)) THEN
            err(138)
          END;
        ELSE
          CheckRange(ap, ft^.min, ft^.max);
        END;
      END;
      r := LoadVal(ap);
      r := EmitCast(r, ap.typ, ft);
      PushArg(callId, r);
    END;
  END GenParam;

  PROCEDURE GenCall(VAR x: Item; callId: INTEGER);
    VAR slR: LONGINT;
        hasSL: BOOLEAN;
        pObj: ObjPtr;
  BEGIN
    IF callTop > 0 THEN DEC(callTop) END;
    IF callStack[callId].isIndirect THEN
      EmitIndirectCall(callStack[callId].fnReg,
                       callStack[callId].fnTyp,
                       callStack[callId].args,
                       callStack[callId].nArgs, x);
    ELSIF callStack[callId].procObj # NIL THEN
      pObj := callStack[callId].procObj;
      hasSL := (pObj^.pd # NIL) & (pObj^.pd^.lev > 0);
      IF hasSL THEN
        slR := EmitStaticLink(pObj^.pd^.lev);
      ELSE
        slR := 0D;
      END;
      EmitDirectCall(pObj, slR, hasSL,
                     callStack[callId].args,
                     callStack[callId].nArgs, x);
    ELSE
      SetConInt(x, 0D, notyp);
    END;
  END GenCall;

  PROCEDURE GenResult(VAR x: Item; proc: ObjPtr);
    VAR rt: StrPtr;
  BEGIN
    IF (proc = NIL) OR (proc^.class # Proc) OR (proc^.typ = notyp) THEN
      err(139);
      RETURN
    END;
    rt := proc^.typ;
    IF rt^.form = Range THEN
      IF x.mode = conMd THEN
        IF (LongVal(x) < LONG(rt^.min)) OR (LongVal(x) > LONG(rt^.max)) THEN
          err(138)
        END;
      ELSE
        CheckRange(x, rt^.min, rt^.max);
      END;
    END;
    EmitReturn(TRUE, x, rt);
  END GenResult;

  PROCEDURE GenReturn(proc: ObjPtr);
  BEGIN
    IF (proc # NIL) & (proc^.class = Proc) THEN
      EndFunc(proc^.typ # notyp, proc^.typ);
    ELSE
      EndFunc(FALSE, notyp);
    END;
  END GenReturn;

  (* ---- CASE statement -> native PIR switch.i32 ---- *)

  PROCEDURE GenCase1(VAR x: Item; VAR dispLbl: INTEGER; VAR caseReg: LONGINT;
                     VAR isSigned: BOOLEAN);
    VAR f: StrForm;
  BEGIN
    isSigned := SignedT(x);
    SRTest(x);
    f := x.typ^.form;
    IF (f < Bool) OR ((f > Enum) & (f # Double)) THEN
      err(140)
    END;
    caseReg := LoadI32(x);
    dispLbl := NewLabel();
    EmitJump(dispLbl);
  END GenCase1;

  PROCEDURE GenCase2(VAR endLbl: INTEGER);
  BEGIN
    GenFJ(endLbl);
  END GenCase2;

  PROCEDURE GenCase3(caseReg: LONGINT; dispLbl, elseLbl, endLbl, n: INTEGER;
                     isSigned: BOOLEAN;
                     VAR tab: ARRAY OF LabelRange);
    VAR i: INTEGER;
  BEGIN
    EmitLabelDef(dispLbl);
    IF n = 0 THEN
      EmitJump(elseLbl);
    ELSE
      EStr("    switch.i32 "); EReg(caseReg); EStr(", ");
      ELbl(elseLbl); ELn;
      FOR i := 0 TO n - 1 DO
        IF tab[i].high > tab[i].low THEN
          IF isSigned OR (tab[i].low < 0) THEN
            EStr("        .range_s ");
          ELSE
            EStr("        .range_u ");
          END;
          EInt(tab[i].low); EStr(", "); EInt(tab[i].high);
          EStr(", "); ELbl(tab[i].label); ELn;
        ELSE
          EStr("        .case "); EInt(tab[i].low);
          EStr(", "); ELbl(tab[i].label); ELn;
        END;
      END;
      EStr("    .endswitch"); ELn;
      blockTerm := TRUE;
    END;
    IF endLbl # 0 THEN EmitLabelDef(endLbl) END;
  END GenCase3;

  (* ---- FOR statement ---- *)

  PROCEDURE GenFor1(v: Item; VAR e1: Item);
    VAR f: StrForm;
  BEGIN
    SRTest(v);
    f := v.typ^.form;
    IF (f < Bool) OR ((f > Enum) & (f # Double)) THEN
      err(142);
    END;
  END GenFor1;

  PROCEDURE GenFor2(v: Item; VAR e1, e2: Item;
                    VAR limSlot: INTEGER; VAR limConst: LONGINT;
                    VAR isConstLim: BOOLEAN);
    VAR w: Item;
        limR, sp: LONGINT;
  BEGIN
    w := v; SRTest(w);
    SRTest(e1); SRTest(e2);
    IF w.typ = dbltyp THEN
      IF (e1.typ = inttyp) & (e1.mode = conMd) THEN SetConInt(e1, LongVal(e1), dbltyp) END;
      IF (e2.typ = inttyp) & (e2.mode = conMd) THEN SetConInt(e2, LongVal(e2), dbltyp) END;
    END;
    IF w.typ = e1.typ THEN GenAssign(v, e1) ELSE err(133) END;
    IF w.typ = e2.typ THEN
      IF e2.mode = conMd THEN
        isConstLim := TRUE;
        limConst := LongVal(e2);
        limSlot := -1;
      ELSE
        isConstLim := FALSE;
        limConst := 0D;
        limR := LoadI32(e2);
        limSlot := AllocFrame(4, 4);
        EnsureOpenBlock;
        sp := NewReg();
        EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(limSlot); ELn;
        EStr("    store.i32 "); EReg(limR); EStr(", "); EReg(sp); EStr(", align 4"); ELn;
      END;
    ELSE
      err(117);
      isConstLim := TRUE; limConst := 0D; limSlot := -1;
    END;
  END GenFor2;

  PROCEDURE LoadForLimit(limSlot: INTEGER; limConst: LONGINT;
                         isConstLim: BOOLEAN): LONGINT;
    VAR sp, r: LONGINT;
  BEGIN
    EnsureOpenBlock;
    IF isConstLim THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = const.i32 "); ELong(limConst); ELn;
      RETURN r
    ELSE
      sp := NewReg();
      EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(limSlot); ELn;
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = load.i32 "); EReg(sp); EStr(", align 4"); ELn;
      RETURN r
    END;
  END LoadForLimit;

  PROCEDURE GenFor3(v: Item; e3: Item;
                    limSlot: INTEGER; limConst: LONGINT; isConstLim: BOOLEAN;
                    VAR loopLbl, exitLbl: INTEGER);
    VAR f: StrForm;
        step: LONGINT;
        curR, limR, condR: LONGINT;
        bodyLbl: INTEGER;
  BEGIN
    SRTest(v); f := v.typ^.form;
    SRTest(e3);
    step := LongVal(e3);
    IF step = 0D THEN err(141); step := 1D END;
    loopLbl := NewLabel();
    exitLbl := NewLabel();
    bodyLbl := NewLabel();
    EmitLabelDef(loopLbl);
    curR := LoadI32(v);
    limR := LoadForLimit(limSlot, limConst, isConstLim);
    condR := NewReg();
    IF step > 0D THEN
      EStr("    "); EReg(condR); EStr(" = cmp_le_s.i32 "); EReg(curR); EStr(", "); EReg(limR); ELn;
    ELSE
      EStr("    "); EReg(condR); EStr(" = cmp_ge_s.i32 "); EReg(curR); EStr(", "); EReg(limR); ELn;
    END;
    EStr("    br "); EReg(condR); EStr(", "); ELbl(bodyLbl); EStr(", "); ELbl(exitLbl); ELn;
    blockTerm := TRUE;
    EmitLabelDef(bodyLbl);
  END GenFor3;

  PROCEDURE GenFor4(v: Item; e3: Item;
                    limSlot: INTEGER; limConst: LONGINT; isConstLim: BOOLEAN;
                    loopLbl, exitLbl: INTEGER);
    VAR step: LONGINT;
        curR, limR, inRngR, remR, fitsR, contR, nxtR, castR, dp: LONGINT;
        incLbl: INTEGER;
        al: INTEGER;
        vt: StrPtr;
        vc: Item;
  BEGIN
    vt := v.typ;
    WHILE vt^.form = Range DO vt := vt^.RBaseTyp END;
    step := LongVal(e3);
    IF step = 0D THEN step := 1D END;
    EnsureOpenBlock;
    (* Check in i32 via unsigned remaining distance so MIN/MAX(LONGINT) never wraps *)
    vc := v;
    curR := LoadI32(vc);
    limR := LoadForLimit(limSlot, limConst, isConstLim);
    inRngR := NewReg();
    remR := NewReg();
    fitsR := NewReg();
    contR := NewReg();
    IF step > 0D THEN
      EStr("    "); EReg(inRngR); EStr(" = cmp_le_s.i32 "); EReg(curR);
      EStr(", "); EReg(limR); ELn;
      EStr("    "); EReg(remR); EStr(" = sub.i32 "); EReg(limR);
      EStr(", "); EReg(curR); ELn;
      EStr("    "); EReg(fitsR); EStr(" = cmp_ge_u.i32 "); EReg(remR);
      EStr(", "); ELong(step); ELn;
    ELSE
      EStr("    "); EReg(inRngR); EStr(" = cmp_ge_s.i32 "); EReg(curR);
      EStr(", "); EReg(limR); ELn;
      EStr("    "); EReg(remR); EStr(" = sub.i32 "); EReg(curR);
      EStr(", "); EReg(limR); ELn;
      EStr("    "); EReg(fitsR); EStr(" = cmp_ge_u.i32 "); EReg(remR);
      EStr(", ");
      IF step = MinDouble THEN EStr("2147483648") ELSE ELong(-step) END;
      ELn;
    END;
    EStr("    "); EReg(contR); EStr(" = and.i8 "); EReg(inRngR);
    EStr(", "); EReg(fitsR); ELn;
    incLbl := NewLabel();
    EStr("    br "); EReg(contR); EStr(", "); ELbl(incLbl); EStr(", "); ELbl(exitLbl); ELn;
    blockTerm := TRUE;
    EmitLabelDef(incLbl);
    nxtR := NewReg();
    EStr("    "); EReg(nxtR); EStr(" = add.i32 "); EReg(curR);
    EStr(", "); ELong(step); ELn;
    castR := EmitCast(nxtR, dbltyp, vt);
    dp := EmitAddr(v);
    (* Store updated control variable *)
    al := TypeAlign(vt);
    CASE vt^.form OF
      Bool, Char, Byte, Enum: EStr("    store.i8 ")
    | Int, Word, Set:         EStr("    store.i16 ")
    ELSE                      EStr("    store.i32 ")
    END;
    EReg(castR); EStr(", "); EReg(dp); EStr(", align "); EInt(al); ELn;
    EmitJump(loopLbl);
    EmitLabelDef(exitLbl);
  END GenFor4;

  (* ---- LOOP / EXIT ---- *)

  PROCEDURE GenLoop1(VAR loopLbl, exitLbl: INTEGER);
  BEGIN
    loopLbl := NewLabel();
    exitLbl := 0;
    EmitLabelDef(loopLbl);
  END GenLoop1;

  PROCEDURE GenExit(VAR exitLbl: INTEGER);
  BEGIN
    GenFJ(exitLbl);
  END GenExit;

  PROCEDURE GenLoop2(loopLbl, exitLbl: INTEGER);
  BEGIN
    EmitJump(loopLbl);
    FixLink(exitLbl);
  END GenLoop2;

  (* ---- Module init ---- *)

  PROCEDURE GenInitMainMod(modList: ObjPtr);
    VAR m: ObjPtr;
        gp, fv, cond: LONGINT;
        retLbl, runLbl: INTEGER;
        i, nLoc: INTEGER;
  BEGIN
    BeginInitFunc(mainmod, -1);
    (* Guard against multiple initialization *)
    gp := NewReg();
    EStr("    "); EReg(gp); EStr(" = addr @M2__"); EId(mainmod^.name); EStr("__inited"); ELn;
    fv := NewReg();
    EStr("    "); EReg(fv); EStr(" = load.i8 "); EReg(gp); EStr(", align 1"); ELn;
    cond := NewReg();
    EStr("    "); EReg(cond); EStr(" = cmp_ne.i8 "); EReg(fv); EStr(", 0"); ELn;
    retLbl := NewLabel();
    runLbl := NewLabel();
    EStr("    br "); EReg(cond); EStr(", "); ELbl(retLbl); EStr(", "); ELbl(runLbl); ELn;
    blockTerm := TRUE;
    EmitLabelDef(retLbl);
    EStr("    ret"); ELn;
    blockTerm := TRUE;
    EmitLabelDef(runLbl);
    EStr("    store.i8 1, "); EReg(gp); EStr(", align 1"); ELn;

    (* Call init functions of all imported modules *)
    m := modList^.next^.next; (* skip Header and mainmod *)
    WHILE m # NIL DO
      EnsureExtInit(m);
      EStr("    call "); EModInitSym(m); EStr("()"); ELn;
      m := m^.next;
    END;

    (* Call init functions of all local modules *)
    nLoc := GetLocalInitCount();
    FOR i := 0 TO nLoc - 1 DO
      EStr("    call @M2__"); EId(mainmod^.name);
      EStr("__locinit_"); EInt(GetLocalInit(i)); EStr("()"); ELn;
    END;
  END GenInitMainMod;

  PROCEDURE InitM2CM;
  BEGIN
    callTop := 0;
    curPrio := 0;
  END InitM2CM;

END M2CA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
