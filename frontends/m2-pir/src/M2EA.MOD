IMPLEMENTATION MODULE M2EA; (* Hermann Seiler 19.4.85 / 10.6.86 / 21.3.91 *)
                            (* PIR v1.0.0 refactoring, 2026               *)

  FROM SYSTEM IMPORT VAL;
  FROM M2DA IMPORT
       ObjPtr, StrPtr, ParPtr, ObjClass, StrForm, Standard, ConstValue,
       rngchk, PtrSize, TypeAlign,
       notyp, undftyp, booltyp, chartyp, inttyp, bitstyp, dbltyp,
       lwordtyp, realtyp, lrltyp, proctyp, stringtyp, addrtyp,
       bytetyp, wordtyp,
       WordSize, MaxChar, MinInt, MaxInt, MinDouble, MaxDouble;
  FROM M2SA IMPORT Symbol, Mark;
  FROM M2HA IMPORT
       ItemMode, Item, ShiType, curLev,
       LongVal, WordVal, SimpleC, SignedT, SimpleT, RealT,
       SetConInt, SetGlbVar, SetLocVar,
       EmitAddr, LoadVal, LoadI32, LoadBool, EmitCast,
       Move, LoadAdr, Neg1, Abs1, Cap1, Com1, Odd1, IncDec, FMonad,
       Add2, Sub2, Mul2, Div2, Mod2, And2, Or2, Eor2, In2,
       Shi2, Ash2, FDyad, CmpOp, SetCmpOp, ConvertTyp,
       ConIndex, VarIndex, GetHigh, GetHighI32,
       CheckRange, CheckClimit, CheckHigh, CheckPointer, InForBound,
       GenHalt, GenHaltVal, EmitJump;
  FROM M2LA IMPORT
       blockTerm, inFunc, NewReg, NewLabel, AllocFrame,
       EnsureOpenBlock, EmitLabelDef,
       EStr, EInt, ELong, EReg, ELbl, ELn;
  IMPORT M2RT;

  VAR mask : ARRAY [0..32] OF LONGINT;
      wtab : ARRAY [1..wtabmax] OF RECORD
               slotOff: INTEGER;
               recTyp:  StrPtr;
             END;

  PROCEDURE err(n: INTEGER);
  BEGIN Mark(n)
  END err;

  PROCEDURE GlbVarStartAdr(): INTEGER;
  BEGIN RETURN 0
  END GlbVarStartAdr;

  PROCEDURE LocVarStartAdr(): INTEGER;
  BEGIN RETURN PtrSize (* offset 0 reserved for static link *)
  END LocVarStartAdr;

  PROCEDURE AlignUp(adr, al: INTEGER): INTEGER;
    VAR la: LONGINT;
  BEGIN
    IF al <= 1 THEN RETURN adr END;
    la := ((LONG(adr) + LONG(al) - 1D) DIV LONG(al)) * LONG(al);
    IF la > LONG(MaxInt) THEN err(211); RETURN adr END;
    RETURN SHORT(la)
  END AlignUp;

  PROCEDURE AllocVar(obj: ObjPtr; VAR adr: INTEGER);
    VAR al, sz: INTEGER;
  BEGIN
    al := TypeAlign(obj^.typ);
    sz := obj^.typ^.size;
    IF sz < 1 THEN sz := 1 END;
    adr := AlignUp(adr, al);
    obj^.vadr := adr;
    IF adr <= MaxInt - sz THEN adr := adr + sz ELSE err(211) END;
  END AllocVar;

  PROCEDURE AllocPar(par: ParPtr; VAR adr: INTEGER);
    VAR al, sz: INTEGER;
  BEGIN
    IF (par^.typ^.form = Array) & par^.typ^.dyn THEN
      (* Descriptor: ptr (PtrSize) + high (4 bytes) *)
      al := TypeAlign(addrtyp);
      sz := PtrSize + 4;
    ELSIF par^.varpar THEN
      al := TypeAlign(addrtyp);
      sz := PtrSize;
    ELSE
      al := TypeAlign(par^.typ);
      sz := par^.typ^.size;
      IF sz < 1 THEN sz := 1 END;
    END;
    adr := AlignUp(adr, al);
    IF adr <= MaxInt - sz THEN adr := adr + sz ELSE err(211) END;
  END AllocPar;

  PROCEDURE AllocFld(obj: ObjPtr; VAR adr: INTEGER);
    VAR al, sz: INTEGER;
  BEGIN
    al := TypeAlign(obj^.typ);
    sz := obj^.typ^.size;
    IF sz < 0 THEN sz := 0 END;
    adr := AlignUp(adr, al);
    obj^.offset := adr;
    IF adr <= MaxInt - sz THEN adr := adr + sz ELSE err(211) END;
  END AllocFld;

  PROCEDURE SRTest(VAR x: Item);
  BEGIN
    WHILE (x.typ # NIL) & (x.typ^.form = Range) DO
      x.typ := x.typ^.RBaseTyp
    END;
  END SRTest;

  PROCEDURE Pow2(n: INTEGER): LONGINT;
    VAR r: LONGINT;
        k: INTEGER;
  BEGIN
    r := 1D;
    k := n;
    WHILE k > 0 DO r := r + r; DEC(k) END;
    RETURN r
  END Pow2;

  PROCEDURE SetBaseLimits(VAR x: Item; VAR lo, hi: INTEGER);
    VAR bt: StrPtr;
  BEGIN
    bt := x.typ^.SBaseTyp;
    IF bt^.form = Enum THEN
      lo := 0; hi := bt^.NofConst - 1;
      x.typ := bt;
    ELSIF bt^.form = Range THEN
      lo := bt^.min; hi := bt^.max;
      x.typ := bt^.RBaseTyp;
    ELSE
      lo := 0; hi := WordSize - 1;
      x.typ := bt;
    END;
  END SetBaseLimits;

  PROCEDURE GenItem(VAR x: Item; y, scope: ObjPtr);
    VAR widx: INTEGER;
  BEGIN
    IF y = NIL THEN
      SetGlbVar(x, 0, 0, undftyp);
      err(50);
      RETURN
    END;
    CASE y^.class OF
      Const:
        SetConInt(x, 0D, y^.typ);
        x.val := y^.conval;
    | Typ:
        SetConInt(x, 0D, y^.typ);
        x.mode := typMd;
    | Var:
        IF y^.vmod > 0 THEN
          SetGlbVar(x, y^.vmod, y^.vadr, y^.typ);
        ELSIF y^.vlev = 0 THEN
          SetGlbVar(x, 0, y^.vadr, y^.typ);
          x.obj := y;
        ELSE
          SetLocVar(x, y^.vlev, y^.vadr, y^.typ,
                    y^.varpar OR ((y^.typ^.form = Array) & y^.typ^.dyn),
                    (y^.typ^.form = Array) & y^.typ^.dyn);
          IF NOT y^.varpar THEN x.obj := y END;
        END;
    | Field:
        widx := scope^.name;
        IF (widx >= 1) & (widx <= wlev) & (widx <= wtabmax) THEN
          SetLocVar(x, -1, wtab[widx].slotOff, y^.typ, TRUE, FALSE);
          x.off := y^.offset;
        ELSE
          SetGlbVar(x, 0, 0, undftyp);
          err(50);
        END;
    | Proc:
        SetConInt(x, 0D, y^.typ);
        x.mode := procMd;
        x.proc := y;
    | Code:
        SetConInt(x, 0D, y^.typ);
        x.mode := codMd;
        x.proc := y;
    | Module:
        SetGlbVar(x, 0, 0, y^.typ);
        err(107);
    | Temp, Header:
        SetGlbVar(x, 0, 0, undftyp);
        err(50);
    END;
  END GenItem;

  PROCEDURE GenIndex(VAR x, y: Item);
    VAR i, up, low, elsize: INTEGER;
        inxt, elet: StrPtr;
        hiReg, idxR, adjR, lv: LONGINT;
        inBnd: BOOLEAN;
  BEGIN
    SRTest(y);
    IF x.typ^.form # Array THEN
      err(109);
      RETURN
    END;
    IF x.mode # varMd THEN
      err(108);
      RETURN
    END;
    elet := x.typ^.ElemTyp;
    elsize := elet^.size;
    IF x.typ^.dyn THEN
      IF (y.typ = inttyp) OR (y.typ = dbltyp) THEN
        hiReg := GetHighI32(x);
        CheckHigh(y, hiReg);
        VarIndex(x, y, elsize);
      ELSE
        err(109);
      END;
    ELSE
      up := 0; low := 0;
      inxt := x.typ^.IndexTyp;
      IF inxt^.form = Range THEN
        up := inxt^.max; low := inxt^.min;
        inxt := inxt^.RBaseTyp;
      ELSIF inxt^.form = Enum THEN
        up := inxt^.NofConst - 1; low := 0;
      ELSIF inxt^.form = Char THEN
        up := 255; low := 0;
      ELSIF inxt^.form = Bool THEN
        up := 1; low := 0;
      END;
      IF SimpleC(y) THEN
        IF (inxt # y.typ) & NOT((inxt = inttyp) & (y.typ = dbltyp)) THEN
          err(109)
        END;
        lv := LongVal(y);
        IF (LONG(low) <= lv) & (lv <= LONG(up)) THEN
          lv := lv - LONG(low);
          IF (elsize = 0) OR (lv <= LONG(MaxInt DIV elsize)) THEN
            i := elsize * SHORT(lv);
          ELSE
            err(108); i := 0;
          END;
        ELSE
          err(108); i := 0;
        END;
        ConIndex(x, i);
      ELSE
        IF (inxt # y.typ) & NOT((inxt = inttyp) & (y.typ = dbltyp)) THEN
          err(109)
        END;
        inBnd := InForBound(y, LONG(low), LONG(up));
        idxR := LoadI32(y);
        IF low # 0 THEN
          adjR := NewReg();
          EnsureOpenBlock;
          EStr("    "); EReg(adjR); EStr(" = sub.i32 "); EReg(idxR);
          EStr(", "); EInt(low); ELn;
          y.mode := regMd; y.reg := adjR; y.typ := dbltyp;
        ELSE
          y.mode := regMd; y.reg := idxR; y.typ := dbltyp;
        END;
        IF NOT inBnd THEN
          CheckClimit(y, LONG(up - low));
        END;
        VarIndex(x, y, elsize);
      END;
    END;
    x.typ := elet;
  END GenIndex;

  PROCEDURE GenField(VAR x: Item; f: ObjPtr);
  BEGIN
    IF (x.mode = varMd) & (f # NIL) & (f^.class = Field) THEN
      ConIndex(x, f^.offset);
      x.typ := f^.typ;
    ELSE
      err(110);
      SetGlbVar(x, 0, 0, undftyp);
    END;
  END GenField;

  PROCEDURE GenDeRef(VAR x: Item);
    VAR p: LONGINT;
        baseT: StrPtr;
  BEGIN
    IF (x.typ^.form = Pointer) OR (x.typ^.form = Addr) THEN
      IF (x.mode # varMd) & (x.mode # regMd) THEN
        err(111);
        RETURN
      END;
      IF x.typ^.form = Addr THEN baseT := bytetyp
      ELSE baseT := x.typ^.PBaseTyp
      END;
      p := LoadVal(x);
      IF rngchk THEN
        x.mode := regMd; x.reg := p;
        CheckPointer(x);
      END;
      SetGlbVar(x, 0, 0, baseT);
      x.hasPtr := TRUE;
      x.ptrReg := p;
    ELSE
      err(111);
    END;
  END GenDeRef;

  PROCEDURE GenNeg(VAR x: Item);
    VAR f: StrForm;
        z, dmItem: Item;
        lo, hi: INTEGER;
        dm, r: LONGINT;
  BEGIN
    SRTest(x);
    f := x.typ^.form;
    IF f = Set THEN
      z := x;
      SetBaseLimits(z, lo, hi);
      IF (lo >= 0) & (hi >= lo) & (hi < WordSize) THEN
        dm := mask[hi + 1 - lo] * Pow2(lo);
      ELSE
        dm := 65535D;
      END;
      IF x.mode = conMd THEN
        SetConInt(dmItem, dm, x.typ);
        x.val.S := dmItem.val.S - x.val.S;
        SetConInt(x, LONG(VAL(INTEGER, x.val.S)), x.typ);
      ELSE
        Com1(x);
        IF dm # 65535D THEN
          r := NewReg();
          EStr("    "); EReg(r); EStr(" = and.i16 "); EReg(x.reg);
          EStr(", "); ELong(dm); ELn;
          x.reg := r;
        END;
      END;
      RETURN
    END;
    IF x.mode = conMd THEN
      IF f = Int THEN
        IF x.val.I > MinInt THEN x.val.I := -x.val.I; x.val.D := LONG(x.val.I)
        ELSE err(201) END
      ELSIF f = Double THEN
        IF x.val.D > MinDouble THEN x.val.D := -x.val.D
        ELSE err(201) END
      ELSIF f = Real THEN x.val.R := -x.val.R
      ELSIF f = LongReal THEN x.val.X := -x.val.X
      ELSE err(112)
      END;
    ELSE
      IF (f = Int) OR (f = Double) THEN Neg1(x)
      ELSIF (f = Real) OR (f = LongReal) THEN FMonad(NonStand, x)
      ELSE err(112)
      END;
    END;
  END GenNeg;

  PROCEDURE GenNot(VAR x: Item);
    VAR v, r: LONGINT;
  BEGIN
    SRTest(x);
    IF x.typ^.form # Bool THEN
      err(113);
      RETURN
    END;
    IF x.mode = conMd THEN
      SetConInt(x, LONG(ORD(NOT x.val.B)), booltyp);
    ELSE
      EnsureOpenBlock;
      v := LoadBool(x);
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = cmp_eq.i8 "); EReg(v); EStr(", 0"); ELn;
      x.mode := regMd; x.reg := r; x.typ := booltyp;
    END;
  END GenNot;

  PROCEDURE GenAnd(VAR x: Item);
    VAR c, sp: LONGINT;
        slot, skipLbl, rhsLbl: INTEGER;
  BEGIN
    SRTest(x);
    IF x.typ^.form # Bool THEN
      err(122);
      SetConInt(x, 0D, booltyp);
      RETURN
    END;
    IF x.mode = conMd THEN
      IF (NOT x.val.B) & inFunc THEN
        EnsureOpenBlock;
        skipLbl := NewLabel();
        EmitJump(skipLbl);
        x.mode := cocMd;
        x.condSlot := -2;
        x.endLbl := skipLbl;
      END;
      RETURN
    END;
    EnsureOpenBlock;
    c := LoadBool(x);
    slot := AllocFrame(1, 1);
    skipLbl := NewLabel();
    rhsLbl := NewLabel();
    sp := NewReg();
    EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(slot); EStr(" [inbounds]"); ELn;
    EStr("    store.i8 0, "); EReg(sp); EStr(", align 1"); ELn;
    EStr("    br "); EReg(c); EStr(", "); ELbl(rhsLbl); EStr(", "); ELbl(skipLbl); ELn;
    blockTerm := TRUE;
    EmitLabelDef(rhsLbl);
    x.mode := cocMd;
    x.condSlot := slot;
    x.endLbl := skipLbl;
    x.typ := booltyp;
  END GenAnd;

  PROCEDURE GenOr(VAR x: Item);
    VAR c, sp: LONGINT;
        slot, skipLbl, rhsLbl: INTEGER;
  BEGIN
    SRTest(x);
    IF x.typ^.form # Bool THEN
      err(125);
      SetConInt(x, 1D, booltyp);
      RETURN
    END;
    IF x.mode = conMd THEN
      IF x.val.B & inFunc THEN
        EnsureOpenBlock;
        skipLbl := NewLabel();
        EmitJump(skipLbl);
        x.mode := cocMd;
        x.condSlot := -2;
        x.endLbl := skipLbl;
      END;
      RETURN
    END;
    EnsureOpenBlock;
    c := LoadBool(x);
    slot := AllocFrame(1, 1);
    skipLbl := NewLabel();
    rhsLbl := NewLabel();
    sp := NewReg();
    EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(slot); EStr(" [inbounds]"); ELn;
    EStr("    store.i8 1, "); EReg(sp); EStr(", align 1"); ELn;
    EStr("    br "); EReg(c); EStr(", "); ELbl(skipLbl); EStr(", "); ELbl(rhsLbl); ELn;
    blockTerm := TRUE;
    EmitLabelDef(rhsLbl);
    x.mode := cocMd;
    x.condSlot := slot;
    x.endLbl := skipLbl;
    x.typ := booltyp;
  END GenOr;

  PROCEDURE GenSingSet(VAR x, e: Item);
    VAR s: StrPtr;
        v, lo, hi: INTEGER;
        one: Item;
  BEGIN
    SRTest(e);
    s := x.typ;
    SetBaseLimits(x, lo, hi);
    IF e.typ = x.typ THEN
      IF SimpleC(e) THEN
        v := WordVal(e);
        IF (v >= lo) & (v <= hi) & (hi < WordSize) THEN
          SetConInt(x, Pow2(v), s);
        ELSE
          SetConInt(x, 0D, s);
          err(202);
        END;
      ELSE
        CheckRange(e, lo, hi);
        SetConInt(one, 1D, s);
        Shi2(one, e, Lsl);
        x := one;
        x.typ := s;
      END;
    ELSE
      err(116);
      SetConInt(x, 0D, s);
    END;
  END GenSingSet;

  PROCEDURE GenSet(VAR x, e1, e2: Item);
    VAR s: StrPtr;
        lo, hi, v1, v2: INTEGER;
        lv: LONGINT;
        r1, r2, diff, cnt, ok, m1, m2, sh, res: LONGINT;
  BEGIN
    SRTest(e1); SRTest(e2);
    s := x.typ;
    SetBaseLimits(x, lo, hi);
    IF (e1.typ = x.typ) & (e2.typ = x.typ) THEN
      IF SimpleC(e1) & SimpleC(e2) THEN
        v1 := WordVal(e1);
        v2 := WordVal(e2);
        IF (lo <= v1) & (v1 <= hi) & (lo <= v2) & (v2 <= hi) & (hi < WordSize) THEN
          IF v1 <= v2 THEN
            lv := mask[v2 + 1 - v1] * Pow2(v1);
            SetConInt(x, lv, s);
          ELSE
            SetConInt(x, 0D, s);
          END;
        ELSE
          SetConInt(x, 0D, s);
          err(202);
        END;
      ELSE
        EnsureOpenBlock;
        CheckRange(e1, lo, hi);
        CheckRange(e2, lo, hi);
        r1 := LoadI32(e1);
        r2 := LoadI32(e2);
        ok := NewReg();
        EStr("    "); EReg(ok); EStr(" = cmp_le_s.i32 "); EReg(r1); EStr(", "); EReg(r2); ELn;
        diff := NewReg();
        EStr("    "); EReg(diff); EStr(" = sub.i32 "); EReg(r2); EStr(", "); EReg(r1); ELn;
        cnt := NewReg();
        EStr("    "); EReg(cnt); EStr(" = add.i32 "); EReg(diff); EStr(", 1"); ELn;
        m1 := NewReg();
        EStr("    "); EReg(m1); EStr(" = shl.i32 1, "); EReg(cnt); ELn;
        m2 := NewReg();
        EStr("    "); EReg(m2); EStr(" = sub.i32 "); EReg(m1); EStr(", 1"); ELn;
        sh := NewReg();
        EStr("    "); EReg(sh); EStr(" = shl.i32 "); EReg(m2); EStr(", "); EReg(r1); ELn;
        m1 := NewReg();
        EStr("    "); EReg(m1); EStr(" = select.i32 "); EReg(ok); EStr(", "); EReg(sh); EStr(", 0"); ELn;
        res := NewReg();
        EStr("    "); EReg(res); EStr(" = trunc.i16 "); EReg(m1); ELn;
        SetConInt(x, 0D, s);
        x.mode := regMd; x.reg := res;
      END;
    ELSE
      err(116);
      SetConInt(x, 0D, s);
    END;
  END GenSet;

  PROCEDURE GenIn(VAR x, y: Item);
    VAR f: StrForm; s: StrPtr;
        lo, hi: INTEGER;
        lv: LONGINT;
        b: BOOLEAN;
  BEGIN
    SRTest(x);
    f := x.typ^.form;
    s := y.typ;
    IF (((Bool <= f) & (f <= Enum)) OR (f = Double)) & (y.typ^.form = Set) THEN
      SetBaseLimits(y, lo, hi);
      IF (x.typ = y.typ) OR ((s = bitstyp) & (x.typ = dbltyp)) THEN
        y.typ := s;
        IF SimpleC(x) & (y.mode = conMd) THEN
          lv := LongVal(x);
          IF (lv >= LONG(lo)) & (lv <= LONG(hi)) & (hi < WordSize) THEN
            b := SHORT(lv) IN y.val.S;
            SetConInt(x, LONG(ORD(b)), booltyp);
          ELSE
            SetConInt(x, 0D, booltyp);
          END;
        ELSE
          In2(x, y);
        END;
      ELSE
        SetConInt(x, 0D, booltyp);
        err(114);
      END;
    ELSE
      SetConInt(x, 0D, booltyp);
      err(115);
    END;
    x.typ := booltyp;
  END GenIn;

  PROCEDURE GenWith(VAR x: Item; VAR adr: INTEGER);
    VAR p, sp: LONGINT;
        slot: INTEGER;
  BEGIN
    INC(wlev);
    IF wlev > wtabmax THEN
      err(236);
      RETURN
    END;
    EnsureOpenBlock;
    p := EmitAddr(x);
    slot := AllocFrame(PtrSize, TypeAlign(addrtyp));
    sp := NewReg();
    EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(slot); EStr(" [inbounds]"); ELn;
    EStr("    store.ptr "); EReg(p); EStr(", "); EReg(sp); EStr(", align "); EInt(TypeAlign(addrtyp)); ELn;
    wtab[wlev].slotOff := slot;
    wtab[wlev].recTyp := x.typ;
  END GenWith;

  PROCEDURE GenWith2;
  BEGIN
    IF wlev > 0 THEN DEC(wlev) END;
  END GenWith2;

  PROCEDURE CmpU32(a, b: LONGINT): INTEGER;
  BEGIN
    IF a = b THEN RETURN 0 END;
    IF (a >= 0D) & (b < 0D) THEN RETURN -1 END;
    IF (a < 0D) & (b >= 0D) THEN RETURN 1 END;
    IF a < b THEN RETURN -1 ELSE RETURN 1 END;
  END CmpU32;

  PROCEDURE DivModU32(a, b: LONGINT; VAR q, r: LONGINT);
    VAR a1, q1, r1, q2, r2: LONGINT;
  BEGIN
    IF b < 0D THEN
      IF CmpU32(a, b) < 0 THEN q := 0D; r := a
      ELSE q := 1D; r := a - b
      END;
    ELSIF a >= 0D THEN
      q := a DIV b;
      r := a MOD b;
    ELSIF b = 1D THEN
      q := a;
      r := 0D;
    ELSE
      q1 := MaxDouble DIV b;
      r1 := (MaxDouble MOD b) + 1D;
      IF r1 = b THEN q1 := q1 + 1D; r1 := 0D END;
      a1 := (a + MaxDouble) + 1D;
      q2 := a1 DIV b;
      r2 := a1 MOD b;
      IF r1 >= b - r2 THEN
        r := r1 - (b - r2);
        q2 := q2 + 1D;
      ELSE
        r := r1 + r2;
      END;
      q := q1 + q2;
    END;
  END DivModU32;

  PROCEDURE MulDblOverflow(a, b: LONGINT): BOOLEAN;
    VAR u, v, q, r: LONGINT;
  BEGIN
    IF (a = 0D) OR (b = 0D) THEN RETURN FALSE END;
    IF a = MinDouble THEN RETURN (b # 1D) END;
    IF b = MinDouble THEN RETURN (a # 1D) END;
    IF (a = 1D) OR (b = 1D) OR (a = -1D) OR (b = -1D) THEN RETURN FALSE END;
    IF (a > 0D) & (b > 0D) THEN
      RETURN a > (MaxDouble DIV b)
    ELSIF (a < 0D) & (b < 0D) THEN
      RETURN (-a) > (MaxDouble DIV (-b))
    ELSE
      IF a > 0D THEN u := a; v := -b ELSE u := -a; v := b END;
      q := MaxDouble DIV v;
      r := MaxDouble MOD v;
      IF r = v - 1D THEN RETURN u > (q + 1D)
      ELSE RETURN u > q
      END;
    END;
  END MulDblOverflow;

  PROCEDURE FloatToInt32(x: LONGREAL; mode: INTEGER;
                         VAR res: LONGINT; VAR ok: BOOLEAN);
    VAR isNeg: BOOLEAN;
        u, rem, bval, minAbs, half, zero: LONGREAL;
        mag, bit: LONGINT;
  BEGIN
    ok := TRUE;
    res := 0D;
    IF x # x THEN ok := FALSE; RETURN END;
    zero := FLOATD(0);
    isNeg := x < zero;
    IF isNeg THEN u := -x ELSE u := x END;
    minAbs := FLOATD(MaxDouble) + FLOATD(1);
    IF u >= minAbs THEN
      IF isNeg & (u = minAbs) THEN
        res := MinDouble;
      ELSE
        ok := FALSE;
      END;
      RETURN
    END;
    mag := 0D;
    bit := 1073741824D;
    rem := u;
    WHILE bit > 0D DO
      bval := FLOATD(bit);
      IF rem >= bval THEN
        rem := rem - bval;
        mag := mag + bit;
      END;
      bit := bit DIV 2D;
    END;
    half := FLOATD(1) / FLOATD(2);
    IF isNeg THEN
      IF ((mode = 1) & (rem > zero)) OR ((mode = 2) & (rem >= half)) THEN
        IF mag = MaxDouble THEN res := MinDouble
        ELSE res := -(mag + 1D)
        END
      ELSE
        res := -mag
      END
    ELSE
      IF (mode = 2) & (rem >= half) THEN
        IF mag = MaxDouble THEN ok := FALSE
        ELSE res := mag + 1D
        END
      ELSE
        res := mag
      END
    END;
  END FloatToInt32;

  PROCEDURE CheckProcCompat(pt: StrPtr; p: ObjPtr);
    VAR xp, yp: ParPtr;
  BEGIN
    IF p^.pd^.lev # 0 THEN err(127)
    ELSIF pt^.resTyp # p^.typ THEN err(128)
    ELSE
      xp := pt^.firstPar; yp := p^.firstParam;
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
    END;
  END CheckProcCompat;

  PROCEDURE FinishShortCircuit(VAR x, y: Item; isAnd: BOOLEAN);
    VAR cy, sp, sp2, res: LONGINT;
        slot, skipLbl: INTEGER;
  BEGIN
    IF (x.mode = cocMd) & (x.condSlot = -2) THEN
      EmitLabelDef(x.endLbl);
      SetConInt(x, LONG(ORD(x.val.B)), booltyp);
      RETURN
    END;
    IF x.mode = conMd THEN
      IF isAnd THEN
        IF x.val.B THEN x := y ELSE SetConInt(x, 0D, booltyp) END;
      ELSE
        IF x.val.B THEN SetConInt(x, 1D, booltyp) ELSE x := y END;
      END;
      RETURN
    END;
    slot := x.condSlot;
    skipLbl := x.endLbl;
    EnsureOpenBlock;
    cy := LoadBool(y);
    sp := NewReg();
    EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, "); EInt(slot); EStr(" [inbounds]"); ELn;
    EStr("    store.i8 "); EReg(cy); EStr(", "); EReg(sp); EStr(", align 1"); ELn;
    EmitLabelDef(skipLbl);
    sp2 := NewReg();
    EStr("    "); EReg(sp2); EStr(" = ptr_add.iptr %fp, "); EInt(slot); EStr(" [inbounds]"); ELn;
    res := NewReg();
    EStr("    "); EReg(res); EStr(" = load.i8 "); EReg(sp2); EStr(", align 1"); ELn;
    x.mode := regMd; x.reg := res; x.typ := booltyp;
    x.condSlot := -1; x.endLbl := 0;
  END FinishShortCircuit;

  PROCEDURE GenOp(op: Symbol; VAR x, y: Item);
    VAR f, g: StrForm;
        xval, yval: ConstValue;
        b: BOOLEAN;
        ld, lq, lr: LONGINT;
        cmp: INTEGER;
  BEGIN
    IF op = and THEN
      SRTest(y);
      IF y.typ^.form # Bool THEN err(122) END;
      FinishShortCircuit(x, y, TRUE);
      RETURN
    ELSIF op = or THEN
      SRTest(y);
      IF y.typ^.form # Bool THEN err(125) END;
      FinishShortCircuit(x, y, FALSE);
      RETURN
    END;

    SRTest(x); f := x.typ^.form;
    SRTest(y); g := y.typ^.form;

    IF ((op = eql) OR (op = neq)) &
       (((x.mode = procMd) & (g = ProcTyp)) OR ((f = ProcTyp) & (y.mode = procMd))) THEN
      IF x.mode = procMd THEN
        CheckProcCompat(y.typ, x.proc);
        x.typ := y.typ; f := ProcTyp;
      ELSE
        CheckProcCompat(x.typ, y.proc);
        y.typ := x.typ; g := ProcTyp;
      END;
    ELSIF x.typ # y.typ THEN
      IF (f = Int) & (x.mode = conMd) & ((g = Double) OR (g = LWord) OR (g = Addr)) THEN
        SetConInt(x, LongVal(x), y.typ); f := g
      ELSIF (g = Int) & (y.mode = conMd) & ((f = Double) OR (f = LWord) OR (f = Addr)) THEN
        SetConInt(y, LongVal(y), x.typ); g := f
      ELSIF (f = Double) & (x.mode = conMd) & ((g = LWord) OR (g = Addr)) THEN
        x.typ := y.typ; f := g
      ELSIF ((f = LWord) OR (f = Addr)) & (g = Double) & (y.mode = conMd) THEN
        y.typ := x.typ; g := f
      ELSIF (f = LWord) & (g = Addr) THEN
        IF (x.mode = conMd) & NOT inFunc THEN x.typ := addrtyp; f := Addr
        ELSE ConvertTyp(addrtyp, x); f := Addr END
      ELSIF (f = Addr) & (g = LWord) THEN
        (* ADDRESS compatible with LONGCARD *)
      ELSIF (f = Real) & (x.mode = conMd) & (g = LongReal) THEN
        x.val.X := LONG(x.val.R); x.typ := y.typ; f := g
      ELSIF (g = Real) & (y.mode = conMd) & (f = LongReal) THEN
        y.val.X := LONG(y.val.R); y.typ := x.typ; g := f
      ELSIF (f = Addr) & ((g = Pointer) OR (g = ProcTyp) OR (g = Opaque)) THEN
        f := g; x.typ := y.typ
      ELSIF ((f = Pointer) OR (f = ProcTyp) OR (f = Opaque)) & (g = Addr) THEN
        g := f; y.typ := x.typ
      ELSIF (f = Double) & (g = Double) THEN
      ELSE err(117)
      END;
    END;

    (* Constant folding *)
    IF (x.mode = conMd) & (y.mode = conMd) &
       (((f # Pointer) & (f # Addr) & (f # Opaque) & (f # ProcTyp)) OR
        ((f = Addr) & ((op = eql) OR (op = neq)))) THEN
      xval := x.val; yval := y.val;
      CASE op OF
        times:
          IF f = Int THEN
            ld := LONG(xval.I) * LONG(yval.I);
            IF (ld < LONG(MinInt)) OR (ld > LONG(MaxInt)) THEN err(203)
            ELSE SetConInt(x, ld, x.typ) END
          ELSIF f = Double THEN
            IF MulDblOverflow(xval.D, yval.D) THEN err(203)
            ELSE SetConInt(x, xval.D * yval.D, x.typ) END
          ELSIF f = LWord THEN
            SetConInt(x, xval.D * yval.D, x.typ)
          ELSIF f = Real THEN x.val.R := xval.R * yval.R
          ELSIF f = LongReal THEN x.val.X := xval.X * yval.X
          ELSIF f = Set THEN
            xval.S := xval.S * yval.S; SetConInt(x, LONG(VAL(INTEGER, xval.S)), x.typ)
          ELSE err(118) END
      | slash:
          IF f = Real THEN
            IF yval.R # 0.0 THEN x.val.R := xval.R / yval.R ELSE err(204) END
          ELSIF f = LongReal THEN
            IF yval.X # FLOATD(0) THEN x.val.X := xval.X / yval.X ELSE err(204) END
          ELSIF f = Set THEN
            xval.S := xval.S / yval.S; SetConInt(x, LONG(VAL(INTEGER, xval.S)), x.typ)
          ELSE err(119) END
      | div:
          IF f = Int THEN
            IF yval.I = 0 THEN err(205)
            ELSIF (xval.I = MinInt) & (yval.I = -1) THEN err(204)
            ELSE SetConInt(x, LONG(xval.I DIV yval.I), x.typ) END
          ELSIF f = Double THEN
            IF yval.D = 0D THEN err(205)
            ELSIF (xval.D = MinDouble) & (yval.D = -1D) THEN err(204)
            ELSE SetConInt(x, xval.D DIV yval.D, x.typ) END
          ELSIF f = LWord THEN
            IF yval.D # 0D THEN DivModU32(xval.D, yval.D, lq, lr); SetConInt(x, lq, x.typ)
            ELSE err(205) END
          ELSE err(120) END
      | mod:
          IF f = Int THEN
            IF yval.I > 0 THEN SetConInt(x, LONG(xval.I MOD yval.I), x.typ) ELSE err(205) END
          ELSIF f = Double THEN
            IF yval.D > 0D THEN SetConInt(x, xval.D MOD yval.D, x.typ) ELSE err(205) END
          ELSIF f = LWord THEN
            IF yval.D # 0D THEN DivModU32(xval.D, yval.D, lq, lr); SetConInt(x, lr, x.typ)
            ELSE err(205) END
          ELSE err(121) END
      | plus:
          IF f = Int THEN
            ld := LONG(xval.I) + LONG(yval.I);
            IF (ld < LONG(MinInt)) OR (ld > LONG(MaxInt)) THEN err(206)
            ELSE SetConInt(x, ld, x.typ) END
          ELSIF f = Double THEN
            IF ((yval.D > 0D) & (xval.D > MaxDouble - yval.D)) OR
               ((yval.D < 0D) & (xval.D < MinDouble - yval.D)) THEN
              err(206)
            ELSE SetConInt(x, xval.D + yval.D, x.typ) END
          ELSIF f = LWord THEN
            SetConInt(x, xval.D + yval.D, x.typ)
          ELSIF f = Real THEN x.val.R := xval.R + yval.R
          ELSIF f = LongReal THEN x.val.X := xval.X + yval.X
          ELSIF f = Set THEN
            xval.S := xval.S + yval.S; SetConInt(x, LONG(VAL(INTEGER, xval.S)), x.typ)
          ELSE err(123) END
      | minus:
          IF f = Int THEN
            ld := LONG(xval.I) - LONG(yval.I);
            IF (ld < LONG(MinInt)) OR (ld > LONG(MaxInt)) THEN err(207)
            ELSE SetConInt(x, ld, x.typ) END
          ELSIF f = Double THEN
            IF ((yval.D < 0D) & (xval.D > MaxDouble + yval.D)) OR
               ((yval.D > 0D) & (xval.D < MinDouble + yval.D)) THEN
              err(207)
            ELSE SetConInt(x, xval.D - yval.D, x.typ) END
          ELSIF f = LWord THEN
            SetConInt(x, xval.D - yval.D, x.typ)
          ELSIF f = Real THEN x.val.R := xval.R - yval.R
          ELSIF f = LongReal THEN x.val.X := xval.X - yval.X
          ELSIF f = Set THEN
            xval.S := xval.S - yval.S; SetConInt(x, LONG(VAL(INTEGER, xval.S)), x.typ)
          ELSE err(124) END
      | eql, neq, lss, leq, gtr, geq:
          b := FALSE;
          IF f = Int THEN
            CASE op OF
              eql: b := xval.I = yval.I  | neq: b := xval.I # yval.I
            | lss: b := xval.I < yval.I  | leq: b := xval.I <= yval.I
            | gtr: b := xval.I > yval.I  | geq: b := xval.I >= yval.I
            END
          ELSIF f = Double THEN
            CASE op OF
              eql: b := xval.D = yval.D  | neq: b := xval.D # yval.D
            | lss: b := xval.D < yval.D  | leq: b := xval.D <= yval.D
            | gtr: b := xval.D > yval.D  | geq: b := xval.D >= yval.D
            END
          ELSIF f = LWord THEN
            cmp := CmpU32(xval.D, yval.D);
            CASE op OF
              eql: b := cmp = 0  | neq: b := cmp # 0
            | lss: b := cmp < 0  | leq: b := cmp <= 0
            | gtr: b := cmp > 0  | geq: b := cmp >= 0
            END
          ELSIF f = Addr THEN
            IF op = eql THEN b := xval.D = yval.D
            ELSIF op = neq THEN b := xval.D # yval.D
            ELSE err(126)
            END
          ELSIF (f = Char) OR (f = Enum) OR (f = Byte) THEN
            CASE op OF
              eql: b := xval.Ch = yval.Ch  | neq: b := xval.Ch # yval.Ch
            | lss: b := xval.Ch < yval.Ch  | leq: b := xval.Ch <= yval.Ch
            | gtr: b := xval.Ch > yval.Ch  | geq: b := xval.Ch >= yval.Ch
            END
          ELSIF f = Bool THEN
            CASE op OF
              eql: b := xval.B = yval.B  | neq: b := xval.B # yval.B
            | lss: b := xval.B < yval.B  | leq: b := xval.B <= yval.B
            | gtr: b := xval.B > yval.B  | geq: b := xval.B >= yval.B
            END
          ELSIF f = Set THEN
            CASE op OF
              eql: b := xval.S = yval.S  | neq: b := xval.S # yval.S
            | leq: b := xval.S <= yval.S | geq: b := xval.S >= yval.S
            ELSE err(126)
            END
          ELSIF f = Real THEN
            CASE op OF
              eql: b := xval.R = yval.R  | neq: b := xval.R # yval.R
            | lss: b := xval.R < yval.R  | leq: b := xval.R <= yval.R
            | gtr: b := xval.R > yval.R  | geq: b := xval.R >= yval.R
            END
          ELSIF f = LongReal THEN
            CASE op OF
              eql: b := xval.X = yval.X  | neq: b := xval.X # yval.X
            | lss: b := xval.X < yval.X  | leq: b := xval.X <= yval.X
            | gtr: b := xval.X > yval.X  | geq: b := xval.X >= yval.X
            END
          ELSE err(126)
          END;
          SetConInt(x, LONG(ORD(b)), booltyp);
      ELSE err(126)
      END;
      RETURN
    END;

    (* Runtime PIR code generation *)
    CASE op OF
      times:
        IF (f = Int) OR (f = Double) OR (f = LWord) THEN Mul2(x, y)
        ELSIF (f = Real) OR (f = LongReal) THEN FDyad(times, x, y)
        ELSIF f = Set THEN And2(x, y)
        ELSE err(118) END
    | slash:
        IF (f = Real) OR (f = LongReal) THEN FDyad(slash, x, y)
        ELSIF f = Set THEN Eor2(x, y)
        ELSE err(119) END
    | div:
        IF (f = Int) OR (f = Double) OR (f = LWord) THEN Div2(x, y)
        ELSE err(120) END
    | rem:
        err(200)
    | mod:
        IF (f = Int) OR (f = Double) OR (f = LWord) THEN Mod2(x, y)
        ELSE err(121) END
    | plus:
        IF (f = Int) OR (f = Double) OR (f = LWord) OR (f = Addr) THEN Add2(x, y)
        ELSIF (f = Real) OR (f = LongReal) THEN FDyad(plus, x, y)
        ELSIF f = Set THEN Or2(x, y)
        ELSE err(123) END
    | minus:
        IF (f = Int) OR (f = Double) OR (f = LWord) OR (f = Addr) THEN Sub2(x, y)
        ELSIF (f = Real) OR (f = LongReal) THEN FDyad(minus, x, y)
        ELSIF f = Set THEN Com1(y); And2(x, y)
        ELSE err(124) END
    | eql, neq:
        IF ((f <= Double) & (f # Word)) OR (f = Set) OR
           (f = Pointer) OR (f = Addr) OR (f = Opaque) OR (f = ProcTyp) THEN
          CmpOp(op, x, y)
        ELSIF (f = Real) OR (f = LongReal) THEN FDyad(op, x, y)
        ELSE err(126) END
    | lss, gtr:
        IF (f = Int) OR (f = Double) OR (f <= Enum) OR (f = LWord) OR (f = Addr) THEN
          CmpOp(op, x, y)
        ELSIF (f = Real) OR (f = LongReal) THEN FDyad(op, x, y)
        ELSE err(126) END
    | leq, geq:
        IF (f = Int) OR (f = Double) OR (f <= Enum) OR (f = LWord) OR (f = Addr) THEN
          CmpOp(op, x, y)
        ELSIF (f = Real) OR (f = LongReal) THEN FDyad(op, x, y)
        ELSIF f = Set THEN SetCmpOp(op, x, y)
        ELSE err(126) END
    ELSE err(126)
    END;
  END GenOp;

  PROCEDURE GenStParam(VAR p, x: Item; fctno: Standard;
                       parno: INTEGER; morepar: BOOLEAN);
    VAR restyp: StrPtr; f: StrForm;
        y, z: Item;
        shi: ShiType;
        li, loL: LONGINT;
        i, lo, hi, hiW, loW: INTEGER;
        r, r2, dp: LONGINT;
        lr: LONGREAL;
        fok: BOOLEAN;
  BEGIN
    IF parno = 0 THEN
      restyp := p.proc^.typ;
      IF (fctno # Dec) & (fctno # Inc) & (fctno # Max) & (fctno # Min) THEN
        SRTest(x)
      END;
      f := x.typ^.form;
      CASE fctno OF
        Abs:
          restyp := x.typ;
          IF f = Int THEN
            IF x.mode = conMd THEN
              IF x.val.I = MinInt THEN err(201)
              ELSE SetConInt(x, ABS(LongVal(x)), x.typ) END
            ELSE Abs1(x) END
          ELSIF f = Double THEN
            IF x.mode = conMd THEN
              IF x.val.D = MinDouble THEN err(201)
              ELSE SetConInt(x, ABS(x.val.D), x.typ) END
            ELSE Abs1(x) END
          ELSIF (f = Real) OR (f = LongReal) THEN
            IF x.mode = conMd THEN
              IF f = Real THEN x.val.R := ABS(x.val.R) ELSE x.val.X := ABS(x.val.X) END
            ELSE FMonad(Abs, x) END
          ELSE err(144) END

      | Adr:
          IF (x.mode = varMd) OR (x.mode = procMd) OR
             ((x.mode = conMd) & (x.typ^.form = String)) THEN
            LoadAdr(x);
          ELSE
            err(144);
            SetConInt(x, 0D, addrtyp);
          END;

      | Cap:
          IF f = Char THEN
            IF x.mode = conMd THEN SetConInt(x, LONG(ORD(CAP(x.val.Ch))), chartyp)
            ELSE Cap1(x) END
          ELSE err(144) END

      | Chr:
          IF ((f >= Byte) & (f <= Enum)) OR (f = Double) THEN
            IF x.mode = conMd THEN
              li := LongVal(x);
              IF (li < 0D) OR (li > 255D) THEN err(138); li := 0D END;
              SetConInt(x, li, chartyp);
            ELSE
              CheckClimit(x, 255D);
              ConvertTyp(chartyp, x);
            END;
          ELSE err(144) END

      | Float:
          IF (f = Int) OR (f = Double) THEN
            IF x.mode = conMd THEN
              x.val.R := FLOAT(LongVal(x)); x.typ := realtyp
            ELSE FMonad(Float, x) END
          ELSE err(144) END

      | FloatD:
          IF (f = Int) OR (f = Double) THEN
            IF x.mode = conMd THEN
              x.val.X := FLOATD(LongVal(x)); x.typ := lrltyp
            ELSE FMonad(FloatD, x) END
          ELSE err(144) END

      | Halt:
          IF (f >= Byte) & (f <= Double) THEN
            IF x.mode = conMd THEN GenHalt(WordVal(x))
            ELSE GenHaltVal(x) END
          ELSE err(144) END;

      | High:
          IF (x.mode = varMd) & (x.typ^.form = Array) THEN
            IF x.typ^.dyn THEN
              GetHigh(x);
            ELSE
              restyp := x.typ^.IndexTyp;
              IF restyp^.form = Range THEN
                i := restyp^.max; restyp := restyp^.RBaseTyp;
              ELSIF restyp^.form = Enum THEN
                i := restyp^.NofConst - 1;
              ELSIF restyp^.form = Char THEN
                i := 255;
              ELSIF restyp^.form = Bool THEN
                i := 1;
              ELSE
                err(144); i := 0;
              END;
              SetConInt(x, LONG(i), restyp);
            END;
          ELSE err(144) END

      | Max:
          IF x.mode = typMd THEN
            restyp := x.typ;
            CASE x.typ^.form OF
              Bool:     SetConInt(x, 1D, booltyp)
            | Char:     SetConInt(x, 255D, chartyp)
            | Int:      SetConInt(x, LONG(MaxInt), inttyp)
            | Enum:     SetConInt(x, LONG(x.typ^.NofConst - 1), x.typ)
            | Double:   SetConInt(x, MaxDouble, dbltyp)
            | LWord:    SetConInt(x, -1D, lwordtyp)
            | Real:     SetConInt(x, 0D, realtyp); x.val.R := M2RT.BitsToReal(2139095039D) (* 0x7F7FFFFF *)
            | LongReal: SetConInt(x, 0D, lrltyp); x.val.X := M2RT.BitsToLongReal(2146435071D, -1D) (* 0x7FEFFFFF_FFFFFFFF *)
            | Range:    SetConInt(x, LONG(x.typ^.max), x.typ^.RBaseTyp); restyp := x.typ
            ELSE        err(144); SetConInt(x, 0D, undftyp)
            END;
          ELSE err(145) END

      | Min:
          IF x.mode = typMd THEN
            restyp := x.typ;
            CASE x.typ^.form OF
              Bool:     SetConInt(x, 0D, booltyp)
            | Char:     SetConInt(x, 0D, chartyp)
            | Int:      SetConInt(x, LONG(MinInt), inttyp)
            | Enum:     SetConInt(x, 0D, x.typ)
            | Double:   SetConInt(x, MinDouble, dbltyp)
            | LWord:    SetConInt(x, 0D, lwordtyp)
            | Real:     SetConInt(x, 0D, realtyp); x.val.R := M2RT.BitsToReal(-8388609D) (* 0xFF7FFFFF *)
            | LongReal: SetConInt(x, 0D, lrltyp); x.val.X := M2RT.BitsToLongReal(-1048577D, -1D) (* 0xFFEFFFFF_FFFFFFFF *)
            | Range:    SetConInt(x, LONG(x.typ^.min), x.typ^.RBaseTyp); restyp := x.typ
            ELSE        err(144); SetConInt(x, 0D, undftyp)
            END;
          ELSE err(145) END

      | Odd:
          IF (f = Int) OR (f = Double) OR (f = Byte) OR (f = LWord) THEN
            IF x.mode = conMd THEN
              SetConInt(x, LONG(ORD(ODD(LongVal(x)))), booltyp)
            ELSE Odd1(x) END
          ELSE err(144) END

      | Ord:
          IF ((f >= Byte) & (f <= Enum)) OR (f = Double) THEN
            IF x.mode = conMd THEN
              SetConInt(x, LongVal(x), inttyp)
            ELSE
              ConvertTyp(inttyp, x)
            END;
          ELSE err(144) END

      | Short:
          IF (f = Double) OR (f = LWord) THEN
            IF x.mode = conMd THEN
              SetConInt(x, LongVal(x), inttyp)
            ELSE ConvertTyp(inttyp, x) END;
            restyp := inttyp;
          ELSIF f = LongReal THEN
            IF x.mode = conMd THEN
              x.val.R := SHORT(x.val.X); x.typ := realtyp
            ELSE FMonad(Short, x) END;
            restyp := realtyp;
          ELSE err(144) END

      | Size:
          IF x.mode = varMd THEN
            IF (x.typ^.form = Array) & x.typ^.dyn THEN
              i := x.typ^.ElemTyp^.size;
              GetHigh(x);
              SetConInt(y, 1D, inttyp);
              Add2(x, y);
              SetConInt(y, LONG(i), inttyp);
              Mul2(x, y);
            ELSE
              SetConInt(x, LONG(x.typ^.size), restyp);
            END;
          ELSIF x.mode = typMd THEN
            SetConInt(x, LONG(x.typ^.size), restyp);
          ELSE
            err(144); SetConInt(x, 0D, restyp);
          END;

      | Tsize:
          IF x.mode = typMd THEN i := x.typ^.size
          ELSE err(145); i := 0 END;
          SetConInt(x, LONG(i), restyp);

      | Long:
          restyp := undftyp;
          IF NOT morepar THEN
            IF ((f >= Byte) & (f <= Word)) OR (f = Set) THEN
              IF x.mode = conMd THEN SetConInt(x, LongVal(x), dbltyp)
              ELSE ConvertTyp(dbltyp, x) END;
              restyp := dbltyp;
            ELSIF f = Real THEN
              IF x.mode = conMd THEN x.val.X := LONG(x.val.R); x.typ := lrltyp
              ELSE FMonad(Long, x) END;
              restyp := lrltyp;
            ELSE err(144) END;
          ELSE
            IF (f = Int) OR (f = Word) THEN restyp := x.typ
            ELSE err(144) END;
          END;

      | Dec, Inc:
          z := x; SRTest(z);
          f := z.typ^.form;
          IF NOT morepar THEN
            IF (x.mode = varMd) & (((f >= Byte) & (f <= Double)) OR (f = Addr)) THEN
              SetConInt(y, 1D, z.typ);
              IncDec(x, y, fctno = Inc);
            ELSE err(144) END;
          ELSE
            IF (x.mode = varMd) & (((f >= Byte) & (f <= Double)) OR (f = Addr)) THEN
              restyp := x.typ;
            ELSE err(144) END;
          END;

      | Excl, Incl:
          IF NOT morepar THEN err(144)
          ELSIF (x.mode = varMd) & (f = Set) THEN restyp := x.typ
          ELSE err(144) END;

      | Sqrt:
          IF (f = Real) OR (f = LongReal) THEN
            restyp := x.typ; FMonad(Sqrt, x)
          ELSE err(144) END

      | Trunc:
          IF (f = Real) OR (f = LongReal) THEN
            IF x.mode = conMd THEN
              IF f = Real THEN lr := LONG(x.val.R) ELSE lr := x.val.X END;
              FloatToInt32(lr, 0, li, fok);
              IF (NOT fok) OR (li < LONG(MinInt)) OR (li > LONG(MaxInt)) THEN
                err(201); li := 0D
              END;
              SetConInt(x, li, inttyp)
            ELSE FMonad(Trunc, x) END
          ELSE err(144) END

      | TruncD, Entier, Round:
          IF (f = Real) OR (f = LongReal) THEN
            IF x.mode = conMd THEN
              IF f = Real THEN lr := LONG(x.val.R) ELSE lr := x.val.X END;
              IF fctno = TruncD THEN i := 0
              ELSIF fctno = Entier THEN i := 1
              ELSE i := 2 END;
              FloatToInt32(lr, i, li, fok);
              IF NOT fok THEN err(201); li := 0D END;
              SetConInt(x, li, dbltyp)
            ELSE FMonad(fctno, x) END
          ELSE err(144) END

      | XAsh, XLsh, XRot, XMsk:
          IF NOT morepar THEN err(144)
          ELSIF ((f >= Byte) & (f <= Double)) OR (f = Set) OR (f = Addr) THEN
            restyp := x.typ
          ELSE err(144) END

      | Val:
          restyp := undftyp;
          IF NOT morepar THEN err(144)
          ELSIF x.mode = typMd THEN restyp := x.typ
          ELSE err(144) END

      | NonStand:
      END;
      p := x;
      p.typ := restyp;

    ELSIF parno = 1 THEN
      SRTest(x);
      f := x.typ^.form;
      CASE fctno OF
        Long:
          IF p.typ # undftyp THEN
            IF (f = Int) OR (f = Word) THEN
              IF (p.mode = conMd) & (x.mode = conMd) THEN
                hiW := WordVal(p);
                loW := WordVal(x);
                loL := LONG(loW);
                IF loL < 0D THEN loL := loL + 65536D END;
                li := LONG(hiW) * 65536D + loL;
                SetConInt(p, li, dbltyp);
              ELSE
                EnsureOpenBlock;
                r := EmitCast(LoadVal(p), p.typ, dbltyp);
                r2 := NewReg();
                EStr("    "); EReg(r2); EStr(" = shl.i32 "); EReg(r); EStr(", 16"); ELn;
                r := LoadVal(x);
                dp := NewReg();
                EStr("    "); EReg(dp); EStr(" = zext.i32 "); EReg(r); ELn;
                r := NewReg();
                EStr("    "); EReg(r); EStr(" = or.i32 "); EReg(r2); EStr(", "); EReg(dp); ELn;
                p.mode := regMd; p.reg := r; p.typ := dbltyp;
              END;
            ELSE err(144) END;
          END;

      | Dec, Inc:
          IF p.typ # notyp THEN
            IF (f = Int) OR (f = Double) OR (f = LWord) THEN
              IncDec(p, x, fctno = Inc);
            ELSE err(144) END;
          END;
          p.typ := notyp;

      | Excl, Incl:
          IF p.typ # notyp THEN
            restyp := p.typ;
            z := p;
            SetBaseLimits(z, lo, hi);
            IF (x.typ = z.typ) OR ((restyp = bitstyp) & (x.typ = dbltyp)) THEN
              EnsureOpenBlock;
              dp := EmitAddr(p);
              r := NewReg();
              EStr("    "); EReg(r); EStr(" = load.i16 "); EReg(dp);
              EStr(", align "); EInt(TypeAlign(bitstyp)); ELn;
              IF SimpleC(x) THEN
                li := LongVal(x);
                IF (li < LONG(lo)) OR (li > LONG(hi)) THEN err(60); i := 0
                ELSE i := SHORT(li) END;
                li := Pow2(i);
                IF fctno = Excl THEN li := 65535D - li END;
                r2 := NewReg();
                IF fctno = Incl THEN
                  EStr("    "); EReg(r2); EStr(" = or.i16 "); EReg(r); EStr(", "); ELong(li); ELn;
                ELSE
                  EStr("    "); EReg(r2); EStr(" = and.i16 "); EReg(r); EStr(", "); ELong(li); ELn;
                END;
              ELSE
                CheckRange(x, lo, hi);
                SetConInt(y, 1D, restyp);
                Shi2(y, x, Lsl);
                IF fctno = Excl THEN Com1(y) END;
                r2 := NewReg();
                IF fctno = Incl THEN
                  EStr("    "); EReg(r2); EStr(" = or.i16 "); EReg(r); EStr(", "); EReg(y.reg); ELn;
                ELSE
                  EStr("    "); EReg(r2); EStr(" = and.i16 "); EReg(r); EStr(", "); EReg(y.reg); ELn;
                END;
              END;
              EStr("    store.i16 "); EReg(r2); EStr(", "); EReg(dp);
              EStr(", align "); EInt(TypeAlign(bitstyp)); ELn;
            ELSE err(144) END;
          END;
          p.typ := notyp;

      | XAsh, XLsh, XRot:
          IF f = Int THEN
            IF fctno = XAsh THEN shi := Asl
            ELSIF fctno = XLsh THEN shi := Lsl
            ELSE shi := Rol END;
            Ash2(p, x, shi);
          ELSE err(144) END;

      | XMsk:
          IF (x.mode = conMd) & (f = Int) THEN
            i := x.val.I;
            IF (i < 0) OR (i > 32) THEN err(144); i := 0 END;
            SetConInt(y, mask[i], p.typ);
            And2(p, y);
          ELSE err(144) END;

      | Val:
          ConvertTyp(p.typ, x);
          p := x;

      ELSE err(64)
      END;
    ELSE
      err(64);
    END;
  END GenStParam;

  PROCEDURE GenStFct(fctno: Standard; parno: INTEGER);
    VAR must: INTEGER;
  BEGIN
    CASE fctno OF
      Abs, Adr, Cap, Chr, Float, FloatD, High, Max, Min,
      Odd, Ord, Short, Size, Tsize, Trunc, TruncD: must := 1;
    | Excl, Incl, Val: must := 2;
    | Dec, Inc, Long: must := 1;
    | Halt: must := 0;
    | Sqrt, Entier, Round: must := 1;
    | XAsh, XLsh, XRot, XMsk: must := 2;
    | NonStand: must := 0;
    END;
    IF (fctno # NonStand) & (parno < must) THEN err(65) END;
    IF (fctno = Halt) & (parno = 0) THEN GenHalt(0) END;
  END GenStFct;

  PROCEDURE InitM2EM;
    VAR k: INTEGER; exp: LONGINT;
  BEGIN
    wlev := 0;
    exp := 0D; mask[0] := 0D; mask[32] := -1D;
    FOR k := 1 TO 31 DO exp := exp + exp + 1D; mask[k] := exp END;
  END InitM2EM;

END M2EA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
