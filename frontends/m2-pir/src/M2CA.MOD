IMPLEMENTATION MODULE M2CA; (* HS 19.4.85 / 10.6.86 / 29.2.92; WH 9.5.85 *)
                            (* PIR v1.0.0 refactoring, 2026              *)

  FROM M2DA IMPORT
       ObjPtr, StrPtr, ParPtr, ObjClass, StrForm,
       PtrSize, rngchk, TypeAlign, MinDouble,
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
        MaxCallArgs  = 128;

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

  PROCEDURE CheckAssignCompat(dstTyp: StrPtr; VAR src: Item): BOOLEAN;
    VAR dt: StrPtr;
        f, g: StrForm;
        xp, yp: ParPtr;
  BEGIN
    SRTest(src);
    IF (dstTyp = NIL) OR (src.typ = NIL) OR
       (src.mode = typMd) OR (src.mode = codMd) OR
       ((src.mode # procMd) & ((src.typ = notyp) OR (src.typ^.form = Undef))) THEN
      err(133); RETURN FALSE
    END;
    dt := dstTyp;
    WHILE dt^.form = Range DO dt := dt^.RBaseTyp END;
    f := dt^.form;
    g := src.typ^.form;

    IF f = ProcTyp THEN
      IF src.mode = procMd THEN
        IF src.proc^.pd^.lev # 0 THEN err(127); RETURN FALSE
        ELSIF dt^.resTyp # src.proc^.typ THEN err(128); RETURN FALSE
        ELSE
          xp := dt^.firstPar; yp := src.proc^.firstParam;
          WHILE xp # NIL DO
            IF yp # NIL THEN
              IF (xp^.varpar # yp^.varpar) OR
                 ((xp^.typ # yp^.typ) &
                  ((xp^.typ^.form # Array) OR NOT xp^.typ^.dyn OR
                   (yp^.typ^.form # Array) OR NOT yp^.typ^.dyn OR
                   (xp^.typ^.ElemTyp # yp^.typ^.ElemTyp))) THEN
                err(129); RETURN FALSE
              END;
              yp := yp^.next;
            ELSE err(130); RETURN FALSE END;
            xp := xp^.next;
          END;
          IF yp # NIL THEN err(131); RETURN FALSE END;
        END;
      ELSIF (dt # src.typ) & (g # Addr) THEN
        err(133); RETURN FALSE
      END;
      RETURN TRUE
    END;

    IF src.mode = procMd THEN
      err(133); RETURN FALSE
    END;

    CASE f OF
      Undef:    err(133); RETURN FALSE
    | Byte:     IF src.typ^.size # 1 THEN err(133); RETURN FALSE END
    | Bool:     IF g # Bool THEN err(133); RETURN FALSE END
    | Char:     IF (g # Char) & (g # Byte) THEN err(133); RETURN FALSE END
    | Int:      IF g # Int THEN err(133); RETURN FALSE END
    | Enum:     IF dt # src.typ THEN err(133); RETURN FALSE END
    | Word:     IF src.typ^.size # 2 THEN err(133); RETURN FALSE END
    | LWord:    IF (g # LWord) & (g # Double) & (g # Int) THEN err(133); RETURN FALSE END
    | Double:   IF (g # Double) & (g # Int) THEN err(133); RETURN FALSE END
    | Real:     IF g # Real THEN err(133); RETURN FALSE END
    | LongReal: IF (g # LongReal) & (g # Real) THEN err(133); RETURN FALSE END
    | Addr:     IF (g # Addr) & (g # Pointer) & (g # LWord) &
                   (g # Double) & (g # Int) THEN
                  err(133); RETURN FALSE
                END
    | Pointer:  IF (dt # src.typ) & (g # Addr) THEN err(133); RETURN FALSE END
    | Set:      IF dt # src.typ THEN err(133); RETURN FALSE END
    | Opaque:   IF (dt # src.typ) & (g # Addr) THEN err(133); RETURN FALSE END
    ELSE        err(133); RETURN FALSE
    END;

    IF dstTyp^.form = Range THEN
      IF src.mode = conMd THEN
        IF (LongVal(src) < LONG(dstTyp^.min)) OR (LongVal(src) > LONG(dstTyp^.max)) THEN
          err(138)
        END
      ELSE
        CheckRange(src, dstTyp^.min, dstTyp^.max);
      END;
    END;
    RETURN TRUE
  END CheckAssignCompat;

  PROCEDURE GenAssign(VAR x, y: Item);
    VAR f, g: StrForm;
        s, sadr: INTEGER;
        xt, dt: StrPtr;
  BEGIN
    IF x.mode # varMd THEN err(134); RETURN END;
    SRTest(y);
    xt := x.typ;
    dt := xt;
    WHILE dt^.form = Range DO dt := dt^.RBaseTyp END;
    f := dt^.form;
    g := y.typ^.form;

    IF f = Record THEN
      IF (x.typ = y.typ) & (y.mode = varMd) THEN
        MoveBlock(y, x, x.typ^.size, FALSE)
      ELSE err(133) END
    ELSIF f = Array THEN
      s := x.typ^.size;
      IF (x.typ = y.typ) & NOT x.typ^.dyn & (y.mode = varMd) THEN
        MoveBlock(y, x, s, FALSE)
      ELSIF x.typ^.ElemTyp = chartyp THEN
        IF x.typ^.dyn THEN err(143) END;
        IF (x.typ^.IndexTyp # NIL) & (x.typ^.IndexTyp^.form = Range) THEN
          s := x.typ^.IndexTyp^.max - x.typ^.IndexTyp^.min + 1;
        END;
        IF g = String THEN
          IF y.val.D1 - 1 > s THEN err(146) END;
          MoveBlock(y, x, s, TRUE);
        ELSIF (g = Char) & (y.mode = conMd) THEN
          AllocChar(y.val.Ch, sadr);
          y.typ := stringtyp; y.val.D0 := sadr; y.val.D1 := 2;
          IF s < 1 THEN err(146) END;
          MoveBlock(y, x, s, TRUE);
        ELSE err(133) END;
      ELSE err(133) END
    ELSIF CheckAssignCompat(xt, y) THEN
      IF ((f = Byte) OR (f = Word)) & ((g = Array) OR (g = Record)) THEN
        IF y.mode = varMd THEN
          MoveBlock(y, x, x.typ^.size, FALSE)
        ELSE err(133) END
      ELSE
        x.typ := dt;
        Move(y, x);
        x.typ := xt;
      END;
    END;
  END GenAssign;

  (* ---- Control flow jump helpers ---- *)

  PROCEDURE GenFJ(VAR loc: INTEGER);
  BEGIN
    IF NOT blockTerm THEN
      IF loc = 0 THEN loc := NewLabel() END;
      EmitJump(loc);
    END;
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
    IF (cid >= 0) & (cid < MaxCallDepth) THEN
      IF callStack[cid].nArgs < MaxCallArgs THEN
        callStack[cid].args[callStack[cid].nArgs] := r;
        INC(callStack[cid].nArgs);
      ELSE
        err(226);
      END;
    END;
  END PushArg;

  PROCEDURE PrepCall(VAR x: Item; VAR fp: ParPtr; VAR callId: INTEGER);
    VAR fnR: LONGINT;
  BEGIN
    IF callTop >= MaxCallDepth THEN err(226); callId := -1; fp := NIL; RETURN END;
    callId := callTop;
    INC(callTop);
    callStack[callId].nArgs := 0;
    IF (x.mode = procMd) OR (x.mode = codMd) THEN
      callStack[callId].isIndirect := FALSE;
      callStack[callId].procObj := x.proc;
      callStack[callId].fnTyp := NIL;
      fp := x.proc^.firstParam;
    ELSIF (x.mode # typMd) & (x.mode # conMd) & (x.typ # NIL) & (x.typ^.form = ProcTyp) THEN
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
    VAR ptrR, hiR, cntR, bytesR: LONGINT;
        hiVal, sadr, slot, esz: INTEGER;
        tmp: Item;
  BEGIN
    EnsureOpenBlock;
    IF f^.varpar & (ap.mode # varMd) THEN
      err(137);
      ptrR := NewReg();
      EStr("    "); EReg(ptrR); EStr(" = const.ptr null"); ELn;
      hiR := NewReg();
      EStr("    "); EReg(hiR); EStr(" = const.i32 0"); ELn;
      PushArg(callId, ptrR);
      PushArg(callId, hiR);
      RETURN
    END;
    IF (ap.mode = typMd) OR (ap.mode = procMd) OR (ap.mode = codMd) THEN
      err(133);
      ptrR := NewReg();
      EStr("    "); EReg(ptrR); EStr(" = const.ptr null"); ELn;
      hiR := NewReg();
      EStr("    "); EReg(hiR); EStr(" = const.i32 0"); ELn;
      PushArg(callId, ptrR);
      PushArg(callId, hiR);
      RETURN
    END;
    IF (ap.typ^.form = Array) & ap.typ^.dyn THEN
      IF ap.typ^.ElemTyp = f^.typ^.ElemTyp THEN
        ptrR := EmitAddr(ap);
        hiR := GetHighI32(ap);
        PushArg(callId, ptrR);
        PushArg(callId, hiR);
      ELSIF f^.typ^.ElemTyp = bytetyp THEN
        ptrR := EmitAddr(ap);
        hiR := GetHighI32(ap);
        esz := ap.typ^.ElemTyp^.size;
        IF esz # 1 THEN
          cntR := NewReg();
          EStr("    "); EReg(cntR); EStr(" = add.i32 "); EReg(hiR); EStr(", 1"); ELn;
          bytesR := NewReg();
          EStr("    "); EReg(bytesR); EStr(" = mul.i32 "); EReg(cntR); EStr(", "); EInt(esz); ELn;
          hiR := NewReg();
          EStr("    "); EReg(hiR); EStr(" = sub.i32 "); EReg(bytesR); EStr(", 1"); ELn;
        END;
        PushArg(callId, ptrR);
        PushArg(callId, hiR);
      ELSIF (f^.typ^.ElemTyp = wordtyp) & (ap.typ^.ElemTyp^.size >= 2) &
            (ap.typ^.ElemTyp^.size MOD 2 = 0) THEN
        ptrR := EmitAddr(ap);
        hiR := GetHighI32(ap);
        esz := ap.typ^.ElemTyp^.size DIV 2;
        IF esz # 1 THEN
          cntR := NewReg();
          EStr("    "); EReg(cntR); EStr(" = add.i32 "); EReg(hiR); EStr(", 1"); ELn;
          bytesR := NewReg();
          EStr("    "); EReg(bytesR); EStr(" = mul.i32 "); EReg(cntR); EStr(", "); EInt(esz); ELn;
          hiR := NewReg();
          EStr("    "); EReg(hiR); EStr(" = sub.i32 "); EReg(bytesR); EStr(", 1"); ELn;
        END;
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
    ELSIF (ap.mode = varMd) & (ap.typ^.form = Array) & (ap.typ^.ElemTyp = f^.typ^.ElemTyp) THEN
      ptrR := EmitAddr(ap);
      IF (ap.typ^.IndexTyp # NIL) & (ap.typ^.IndexTyp^.form = Range) THEN
        hiVal := ap.typ^.IndexTyp^.max - ap.typ^.IndexTyp^.min;
      ELSIF (ap.typ^.IndexTyp # NIL) & (ap.typ^.IndexTyp^.form = Enum) THEN
        hiVal := ap.typ^.IndexTyp^.NofConst - 1;
      ELSIF (ap.typ^.IndexTyp # NIL) & (ap.typ^.IndexTyp^.form = Char) THEN
        hiVal := 255;
      ELSIF (ap.typ^.IndexTyp # NIL) & (ap.typ^.IndexTyp^.form = Bool) THEN
        hiVal := 1;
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
    ELSIF (f^.typ^.ElemTyp = chartyp) &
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
    ELSIF (f^.typ^.ElemTyp = wordtyp) & (ap.typ^.form # String) &
          (ap.typ^.size >= 2) & (ap.typ^.size MOD 2 = 0) THEN
      (* ARRAY OF WORD accepts any variable or value of even size >= 2 *)
      IF ap.mode = varMd THEN
        ptrR := EmitAddr(ap);
      ELSE
        slot := AllocFrame(ap.typ^.size, TypeAlign(ap.typ));
        SetLocVar(tmp, -1, slot, ap.typ, FALSE, FALSE);
        Move(ap, tmp);
        ptrR := EmitAddr(tmp);
      END;
      hiVal := (ap.typ^.size DIV 2) - 1;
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
      IF CheckAssignCompat(ft, ap) THEN
        IF ((ft^.form = Byte) OR (ft^.form = Word)) &
           ((ap.typ^.form = Array) OR (ap.typ^.form = Record)) THEN
          slot := AllocFrame(ft^.size, TypeAlign(ft));
          SetLocVar(tmp, -1, slot, ft, FALSE, FALSE);
          MoveBlock(ap, tmp, ft^.size, FALSE);
          r := LoadVal(tmp);
        ELSE
          r := LoadVal(ap);
          r := EmitCast(r, ap.typ, ft);
        END;
        PushArg(callId, r);
      ELSE
        r := NewReg();
        EnsureOpenBlock;
        EStr("    "); EReg(r); EStr(" = const.i32 0"); ELn;
        r := EmitCast(r, dbltyp, ft);
        PushArg(callId, r);
      END;
    END;
  END GenParam;

  PROCEDURE GenCall(VAR x: Item; callId: INTEGER);
    VAR slR: LONGINT;
        hasSL: BOOLEAN;
        pObj: ObjPtr;
  BEGIN
    IF callId < 0 THEN
      SetConInt(x, 0D, notyp);
      RETURN
    END;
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
        slot: INTEGER;
        tmp: Item;
  BEGIN
    IF (proc = NIL) OR (proc^.class # Proc) OR (proc^.typ = notyp) THEN
      err(139);
      RETURN
    END;
    rt := proc^.typ;
    SRTest(x);
    IF CheckAssignCompat(rt, x) THEN
      IF ((rt^.form = Byte) OR (rt^.form = Word)) &
         ((x.typ^.form = Array) OR (x.typ^.form = Record)) THEN
        slot := AllocFrame(rt^.size, TypeAlign(rt));
        SetLocVar(tmp, -1, slot, rt, FALSE, FALSE);
        MoveBlock(x, tmp, rt^.size, FALSE);
        EmitReturn(TRUE, tmp, rt);
      ELSE
        EmitReturn(TRUE, x, rt);
      END;
    END;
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
          IF isSigned OR (tab[i].low < 0D) THEN
            EStr("        .range_s ");
          ELSE
            EStr("        .range_u ");
          END;
          ELong(tab[i].low); EStr(", "); ELong(tab[i].high);
          EStr(", "); ELbl(tab[i].label); ELn;
        ELSE
          EStr("        .case "); ELong(tab[i].low);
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
        r: LONGINT;
  BEGIN
    SRTest(v);
    f := v.typ^.form;
    IF (f < Bool) OR ((f > Enum) & (f # Double)) THEN
      err(142);
    END;
    IF (e1.mode # conMd) & (e1.mode # typMd) & (e1.mode # procMd) &
       (e1.mode # codMd) & (e1.typ # NIL) & SimpleT(e1) THEN
      r := LoadVal(e1);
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
    IF (w.typ = e1.typ) OR ((w.typ = dbltyp) & (e1.typ = inttyp)) THEN
      GenAssign(v, e1)
    ELSE err(133) END;
    IF ((w.typ = e2.typ) OR ((w.typ = dbltyp) & (e2.typ = inttyp))) &
       (e2.mode # typMd) & (e2.mode # procMd) & (e2.mode # codMd) THEN
      IF e2.mode = conMd THEN
        isConstLim := TRUE;
        limConst := LongVal(e2);
        limSlot := -1;
      ELSE
        isConstLim := FALSE;
        limConst := 0D;
        limR := LoadI32(e2);
        limSlot := AllocFrame(4, TypeAlign(dbltyp));
        EnsureOpenBlock;
        sp := NewReg();
        EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(limSlot); EStr(" [inbounds]"); ELn;
        EStr("    store.i32 "); EReg(limR); EStr(", "); EReg(sp);
        EStr(", align "); EInt(TypeAlign(dbltyp)); ELn;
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
      EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(limSlot); EStr(" [inbounds]"); ELn;
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = load.i32 "); EReg(sp);
      EStr(", align "); EInt(TypeAlign(dbltyp)); ELn;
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
    IF (e3.typ^.form # Int) & (e3.typ^.form # Double) THEN
      err(117); step := 1D
    ELSE
      step := LongVal(e3);
      IF step = 0D THEN err(141); step := 1D END;
    END;
    exitLbl := NewLabel();
    bodyLbl := NewLabel();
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
    loopLbl := bodyLbl;
  END GenFor3;

  PROCEDURE GenFor4(v: Item; e3: Item;
                    limSlot: INTEGER; limConst: LONGINT; isConstLim: BOOLEAN;
                    loopLbl, exitLbl: INTEGER);
    VAR step: LONGINT;
        curR, limR, inRngR, remR, fitsR, contR, nxtR, castR, dp: LONGINT;
        incLbl: INTEGER;
        al: INTEGER;
        vt: StrPtr;
        vc, nxtItem: Item;
        needRngChk, isSmall, isSignedSmall, useNativeStep1, useNativeConst: BOOLEAN;
  BEGIN
    vt := v.typ;
    WHILE vt^.form = Range DO vt := vt^.RBaseTyp END;
    step := LongVal(e3);
    IF step = 0D THEN step := 1D END;
    EnsureOpenBlock;

    needRngChk := rngchk & (v.typ^.form = Range);
    IF needRngChk THEN
      IF step > 0D THEN
        IF (isConstLim & (limConst <= LONG(v.typ^.max))) OR
           ((vt^.form = Int) & (v.typ^.max = 32767)) OR
           (((vt^.form = Char) OR (vt^.form = Bool) OR (vt^.form = Enum)) & (v.typ^.max = 255)) THEN
          needRngChk := FALSE
        END;
      ELSE
        IF (isConstLim & (limConst >= LONG(v.typ^.min))) OR
           ((vt^.form = Int) & (v.typ^.min = -32767 - 1)) OR
           (((vt^.form = Char) OR (vt^.form = Bool) OR (vt^.form = Enum)) & (v.typ^.min = 0)) THEN
          needRngChk := FALSE
        END;
      END;
    END;

    isSmall := (vt^.form = Bool) OR (vt^.form = Char) OR (vt^.form = Enum) OR (vt^.form = Int);
    isSignedSmall := (vt^.form = Int);
    useNativeStep1 := isSmall & (NOT needRngChk) & ((step = 1D) OR (step = -1D));
    useNativeConst := FALSE;
    IF isSmall & (NOT needRngChk) & (NOT useNativeStep1) & isConstLim THEN
      IF isSignedSmall THEN
        IF (step > 0D) & (step <= 32767D) & (limConst >= -32768D) & (limConst <= 32767D - step) THEN
          useNativeConst := TRUE
        ELSIF (step < 0D) & (step >= -32767D) & (limConst <= 32767D) & (limConst >= -32768D - step) THEN
          useNativeConst := TRUE
        END;
      ELSE
        IF (step > 0D) & (step <= 255D) & (limConst >= 0D) & (limConst <= 255D - step) THEN
          useNativeConst := TRUE
        ELSIF (step < 0D) & (step >= -255D) & (limConst <= 255D) & (limConst >= -step) THEN
          useNativeConst := TRUE
        END;
      END;
    END;

    IF useNativeStep1 OR useNativeConst THEN
      (* Native i8/i16 single-block latch: no sext.i32, no incLbl, no trunc. *)
      al := TypeAlign(vt);
      dp := EmitAddr(v);
      curR := NewReg();
      EStr("    "); EReg(curR);
      IF isSignedSmall THEN EStr(" = load.i16 ") ELSE EStr(" = load.i8 ") END;
      EReg(dp); EStr(", align "); EInt(al); ELn;
      IF useNativeStep1 THEN
        IF NOT isConstLim THEN
          limR := LoadForLimit(limSlot, limConst, FALSE);
          castR := NewReg();
          EStr("    "); EReg(castR);
          IF isSignedSmall THEN EStr(" = trunc.i16 ") ELSE EStr(" = trunc.i8 ") END;
          EReg(limR); ELn;
          limR := castR;
        END;
        (* Compare cur against lim before incrementing so MAX/MIN extrema never wrap *)
        contR := NewReg();
        EStr("    "); EReg(contR);
        IF step > 0D THEN
          IF isSignedSmall THEN EStr(" = cmp_lt_s.i16 ") ELSE EStr(" = cmp_lt_u.i8 ") END;
        ELSE
          IF isSignedSmall THEN EStr(" = cmp_gt_s.i16 ") ELSE EStr(" = cmp_gt_u.i8 ") END;
        END;
        EReg(curR); EStr(", ");
        IF isConstLim THEN ELong(limConst) ELSE EReg(limR) END;
        ELn;
        nxtR := NewReg();
        EStr("    "); EReg(nxtR);
        IF step > 0D THEN
          IF isSignedSmall THEN EStr(" = add.i16 ") ELSE EStr(" = add.i8 ") END;
          EReg(curR); EStr(", 1"); ELn;
        ELSE
          IF isSignedSmall THEN EStr(" = sub.i16 ") ELSE EStr(" = sub.i8 ") END;
          EReg(curR); EStr(", 1"); ELn;
        END;
        IF isSignedSmall THEN EStr("    store.i16 ") ELSE EStr("    store.i8 ") END;
        EReg(nxtR); EStr(", "); EReg(dp); EStr(", align "); EInt(al); ELn;
      ELSE
        (* Constant limit with guaranteed non-wrapping cur + step in native width *)
        nxtR := NewReg();
        EStr("    "); EReg(nxtR);
        IF step > 0D THEN
          IF isSignedSmall THEN EStr(" = add.i16 ") ELSE EStr(" = add.i8 ") END;
          EReg(curR); EStr(", "); ELong(step); ELn;
        ELSE
          IF isSignedSmall THEN EStr(" = sub.i16 ") ELSE EStr(" = sub.i8 ") END;
          EReg(curR); EStr(", "); ELong(-step); ELn;
        END;
        IF isSignedSmall THEN EStr("    store.i16 ") ELSE EStr("    store.i8 ") END;
        EReg(nxtR); EStr(", "); EReg(dp); EStr(", align "); EInt(al); ELn;
        contR := NewReg();
        EStr("    "); EReg(contR);
        IF step > 0D THEN
          IF isSignedSmall THEN EStr(" = cmp_le_s.i16 ") ELSE EStr(" = cmp_le_u.i8 ") END;
        ELSE
          IF isSignedSmall THEN EStr(" = cmp_ge_s.i16 ") ELSE EStr(" = cmp_ge_u.i8 ") END;
        END;
        EReg(nxtR); EStr(", "); ELong(limConst); ELn;
      END;
      EStr("    br "); EReg(contR); EStr(", "); ELbl(loopLbl); EStr(", "); ELbl(exitLbl); ELn;
      blockTerm := TRUE;
      EmitLabelDef(exitLbl);
      RETURN
    END;

    vc := v;
    curR := LoadI32(vc);
    limR := LoadForLimit(limSlot, limConst, isConstLim);
    incLbl := NewLabel();
    IF (vt^.form # Double) & (step >= -1000000D) & (step <= 1000000D) THEN
      (* 8/16-bit control var: cur + step in i32 cannot overflow i32 *)
      nxtR := NewReg();
      EStr("    "); EReg(nxtR); EStr(" = add.i32 "); EReg(curR);
      EStr(", "); ELong(step); ELn;
      contR := NewReg();
      IF step > 0D THEN
        EStr("    "); EReg(contR); EStr(" = cmp_le_s.i32 "); EReg(nxtR);
        EStr(", "); EReg(limR); ELn;
      ELSE
        EStr("    "); EReg(contR); EStr(" = cmp_ge_s.i32 "); EReg(nxtR);
        EStr(", "); EReg(limR); ELn;
      END;
      EStr("    br "); EReg(contR); EStr(", "); ELbl(incLbl); EStr(", "); ELbl(exitLbl); ELn;
      blockTerm := TRUE;
      EmitLabelDef(incLbl);
    ELSE
      (* Check in i32 via unsigned remaining distance so MIN/MAX(LONGINT) never wraps *)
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
      EStr("    br "); EReg(contR); EStr(", "); ELbl(incLbl); EStr(", "); ELbl(exitLbl); ELn;
      blockTerm := TRUE;
      EmitLabelDef(incLbl);
      nxtR := NewReg();
      EStr("    "); EReg(nxtR); EStr(" = add.i32 "); EReg(curR);
      EStr(", "); ELong(step); ELn;
    END;
    IF needRngChk THEN
      SetConInt(nxtItem, 0D, dbltyp);
      nxtItem.mode := regMd;
      nxtItem.reg := nxtR;
      CheckRange(nxtItem, v.typ^.min, v.typ^.max);
    END;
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
    EStr("    "); EReg(gp); EStr(" = addr @M2__"); EId(mainmod^.name); EStr("__0inited"); ELn;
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
      EStr("__0locinit_"); EInt(GetLocalInit(i)); EStr("()"); ELn;
    END;
  END GenInitMainMod;

  PROCEDURE InitM2CM;
  BEGIN
    callTop := 0;
    curPrio := 0;
  END InitM2CM;

END M2CA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
