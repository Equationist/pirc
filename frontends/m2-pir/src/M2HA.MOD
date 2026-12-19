IMPLEMENTATION MODULE M2HA; (* HS 19.4.85 / 10.6.86 / 28.4.89 / 21.3.91 *)
                            (* PIR v1.0.0 HIR Code Generator, 2026      *)

  FROM SYSTEM IMPORT VAL;
  FROM M2DA IMPORT
       ObjPtr, StrPtr, ParPtr, ObjClass, StrForm, Standard, ConstValue,
       PtrSize, TargetAlign, rngchk, ovflchk, TypeAlign,
       MinInt, MaxInt, MinDouble, MaxDouble,
       notyp, undftyp, booltyp, chartyp, inttyp, cardtyp, bitstyp,
       dbltyp, lwordtyp, realtyp, lrltyp, proctyp, stringtyp,
       addrtyp, wordtyp, bytetyp, mainmod;
  FROM M2SA IMPORT Symbol, Mark;
  FROM M2RA IMPORT FindModByNo;
  FROM M2LA IMPORT
       nextReg, blockTerm, curFrameSz,
       NewReg, NewLabel, AllocFrame, PirTypeName,
       EnsureExtGlobal, EnsureExtFunc, EnsureRtFunc, InternSig,
       SetEntryMode, EnsureOpenBlock, EmitLabelDef,
       DebugEnabled, EmitDbgVar,
       ECh, EStr, EInt, ELong, EReg, ELbl, EReal, ELongReal, ELn,
       EProcSym, EModGlobalSym, EModPrivGlobalSym;

  CONST MaxForTrack = 16;
        MaxDynParams = 32;

  VAR forObj: ARRAY [0..MaxForTrack-1] OF ObjPtr;
      forLo:  ARRAY [0..MaxForTrack-1] OF LONGINT;
      forHi:  ARRAY [0..MaxForTrack-1] OF LONGINT;
      forTop: INTEGER;
      dynAdr: ARRAY [0..MaxDynParams-1] OF INTEGER;
      dynIdx: ARRAY [0..MaxDynParams-1] OF INTEGER;
      nDynParams: INTEGER;

  (* ---- Classification & Constant Helpers ---- *)

  PROCEDURE BaseTyp(t: StrPtr): StrPtr;
  BEGIN
    IF t = NIL THEN RETURN undftyp END;
    WHILE t^.form = Range DO t := t^.RBaseTyp END;
    RETURN t
  END BaseTyp;

  PROCEDURE LongVal(VAR x: Item): LONGINT;
    VAR bt: StrPtr;
        d: LONGINT;
  BEGIN
    bt := BaseTyp(x.typ);
    CASE bt^.form OF
      Bool:               IF x.val.B THEN RETURN 1D ELSE RETURN 0D END
    | Byte, Char, Enum:   RETURN LONG(ORD(x.val.Ch))
    | Int:                RETURN LONG(x.val.I)
    | Word:
        d := LONG(x.val.I);
        IF d < 0D THEN d := d + 65536D END;
        RETURN d
    | Set:
        d := LONG(VAL(INTEGER, x.val.S));
        IF d < 0D THEN d := d + 65536D END;
        RETURN d
    | Double, LWord, Addr: RETURN x.val.D
    ELSE                  RETURN x.val.D
    END;
  END LongVal;

  PROCEDURE WordVal(VAR x: Item): INTEGER;
    VAR d: LONGINT;
  BEGIN
    d := LongVal(x);
    IF d > 32767D THEN d := d - 65536D
    ELSIF d < -32768D THEN d := d + 65536D
    END;
    RETURN SHORT(d)
  END WordVal;

  PROCEDURE SimpleC(VAR x: Item): BOOLEAN;
    VAR bt: StrPtr;
  BEGIN
    IF x.mode # conMd THEN RETURN FALSE END;
    bt := BaseTyp(x.typ);
    RETURN (bt^.form >= Byte) & (bt^.form <= Double)
  END SimpleC;

  PROCEDURE SignedT(VAR x: Item): BOOLEAN;
    VAR f: StrForm;
  BEGIN
    f := x.typ^.form;
    IF f = Range THEN
      RETURN (x.typ^.min < 0)
    END;
    RETURN (f = Int) OR (f = Double)
  END SignedT;

  PROCEDURE SimpleT(VAR x: Item): BOOLEAN;
    VAR bt: StrPtr;
  BEGIN
    bt := BaseTyp(x.typ);
    RETURN (bt^.form >= Byte) & (bt^.form <= Opaque) &
           (bt^.form # Real) & (bt^.form # LongReal)
  END SimpleT;

  PROCEDURE RealT(VAR x: Item): BOOLEAN;
    VAR bt: StrPtr;
  BEGIN
    bt := BaseTyp(x.typ);
    RETURN (bt^.form = Real) OR (bt^.form = LongReal)
  END RealT;

  PROCEDURE ClearItem(VAR x: Item);
  BEGIN
    x.mod := 0; x.lev := 0; x.adr := 0; x.off := 0;
    x.indir := FALSE; x.dynArr := FALSE; x.hasPtr := FALSE;
    x.ptrReg := 0D; x.reg := 0D;
    x.condSlot := -1; x.endLbl := 0;
    x.proc := NIL;
    x.obj := NIL;
    x.val.I := 0; x.val.D := 0D; x.val.R := 0.0; x.val.X := FLOATD(0);
    x.val.B := FALSE; x.val.Ch := 0C; x.val.S := {};
    x.val.prev := NIL;
    x.val.D0 := 0; x.val.D1 := 0; x.val.D2 := 0; x.val.D3 := 0;
  END ClearItem;

  PROCEDURE SetConInt(VAR x: Item; v: LONGINT; ftyp: StrPtr);
    VAR bt: StrPtr;
        iv: INTEGER;
  BEGIN
    ClearItem(x);
    x.mode := conMd;
    x.typ := ftyp;
    x.val.D := v;
    bt := BaseTyp(ftyp);
    CASE bt^.form OF
      Bool:             x.val.B := v # 0D; x.val.Ch := CHR(ORD(x.val.B)); x.val.I := ORD(x.val.B)
    | Byte, Char, Enum: x.val.Ch := CHR(SHORT(v MOD 256D)); x.val.I := ORD(x.val.Ch)
    | Int, Word:
        IF v > 32767D THEN iv := SHORT(v - 65536D)
        ELSIF v < -32768D THEN iv := SHORT(v + 65536D)
        ELSE iv := SHORT(v)
        END;
        x.val.I := iv;
    | Set:
        IF v > 32767D THEN iv := SHORT(v - 65536D)
        ELSIF v < -32768D THEN iv := SHORT(v + 65536D)
        ELSE iv := SHORT(v)
        END;
        x.val.I := iv;
        x.val.S := VAL(BITSET, iv);
    ELSE
    END;
  END SetConInt;

  PROCEDURE SetGlbVar(VAR x: Item; fmod, fadr: INTEGER; ftyp: StrPtr);
  BEGIN
    ClearItem(x);
    x.mode := varMd;
    x.typ := ftyp;
    x.mod := fmod;
    x.lev := 0;
    x.adr := fadr;
  END SetGlbVar;

  PROCEDURE SetLocVar(VAR x: Item; flev, fadr: INTEGER; ftyp: StrPtr;
                      findir, fdyn: BOOLEAN);
  BEGIN
    ClearItem(x);
    x.mode := varMd;
    x.typ := ftyp;
    x.mod := 0;
    x.lev := flev;
    x.adr := fadr;
    x.indir := findir;
    x.dynArr := fdyn;
  END SetLocVar;

  PROCEDURE IsPtrLike(t: StrPtr): BOOLEAN;
    VAR bt: StrPtr;
  BEGIN
    bt := BaseTyp(t);
    RETURN (bt^.form = Pointer) OR (bt^.form = Addr) OR
           (bt^.form = ProcTyp) OR (bt^.form = Opaque) OR (bt^.form = String)
  END IsPtrLike;

  PROCEDURE BitWidth(t: StrPtr): INTEGER;
    VAR bt: StrPtr;
  BEGIN
    bt := BaseTyp(t);
    CASE bt^.form OF
      Byte, Bool, Char, Enum: RETURN 8
    | Int, Word, Set:         RETURN 16
    | Double, LWord:          RETURN 32
    | Real:                   RETURN 32
    | LongReal:               RETURN 64
    | Pointer, Addr, ProcTyp, Opaque: RETURN PtrSize * 8
    ELSE                      RETURN 32
    END;
  END BitWidth;

  (* ---- Address & Value Emission ---- *)

  PROCEDURE EmitSlotAddr(VAR x: Item): LONGINT;
    (* Returns address of the variable's OWN storage slot (without indir or off) *)
    VAR r, base, next: LONGINT;
        k: INTEGER;
        mObj: ObjPtr;
  BEGIN
    EnsureOpenBlock;
    IF x.hasPtr THEN
      RETURN x.ptrReg
    END;
    IF x.lev < 0 THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = ptr_add.iptr %fp, ");
      EInt(x.adr); EStr(" [inbounds]"); ELn;
      RETURN r
    END;
    IF x.mod > 0 THEN
      mObj := FindModByNo(x.mod);
      EnsureExtGlobal(mObj);
      base := NewReg();
      EStr("    "); EReg(base); EStr(" = addr "); EModGlobalSym(mObj); ELn;
    ELSIF x.lev = 0 THEN
      IF x.adr < 0 THEN
        r := NewReg();
        EStr("    "); EReg(r); EStr(" = addr ");
        EModPrivGlobalSym(mainmod, -x.adr); ELn;
        RETURN r
      END;
      base := NewReg();
      EStr("    "); EReg(base); EStr(" = addr "); EModGlobalSym(mainmod); ELn;
    ELSE
      IF x.lev = curLev THEN
        IF x.adr < 0 THEN
          RETURN LONG(-x.adr - 1)
        ELSIF x.adr = 0 THEN
          r := NewReg();
          EStr("    "); EReg(r); EStr(" = copy.ptr %fp"); ELn;
          RETURN r
        ELSE
          r := NewReg();
          EStr("    "); EReg(r); EStr(" = ptr_add.iptr %fp, ");
          EInt(x.adr); EStr(" [inbounds]"); ELn;
          RETURN r
        END;
      ELSE
        (* Walk static links curLev - x.lev times *)
        base := NewReg();
        EStr("    "); EReg(base); EStr(" = load.ptr %fp, align ");
        EInt(TypeAlign(addrtyp)); ELn;
        k := curLev - x.lev - 1;
        WHILE k > 0 DO
          next := NewReg();
          EStr("    "); EReg(next); EStr(" = load.ptr "); EReg(base);
          EStr(", align "); EInt(TypeAlign(addrtyp)); ELn;
          base := next;
          DEC(k);
        END;
      END;
    END;
    IF x.adr # 0 THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = ptr_add.iptr "); EReg(base);
      EStr(", "); EInt(x.adr); EStr(" [inbounds]"); ELn;
      RETURN r
    ELSE
      RETURN base
    END;
  END EmitSlotAddr;

  PROCEDURE EmitAddr(VAR x: Item): LONGINT;
    VAR p, p2: LONGINT;
  BEGIN
    EnsureOpenBlock;
    IF (x.mode = conMd) & (x.typ^.form = String) THEN
      p := NewReg();
      EStr("    "); EReg(p); EStr(" = addr @__str_"); EInt(x.val.D0); ELn;
      RETURN p
    END;
    IF x.mode = procMd THEN
      p := NewReg();
      IF x.proc^.pmod > 0 THEN
        EnsureExtFunc(FindModByNo(x.proc^.pmod), x.proc);
      END;
      EStr("    "); EReg(p); EStr(" = addr ");
      EProcSym(FindModByNo(x.proc^.pmod), x.proc); ELn;
      RETURN p
    END;
    IF x.mode = regMd THEN
      RETURN x.reg
    END;
    p := EmitSlotAddr(x);
    IF x.indir THEN
      p2 := NewReg();
      EStr("    "); EReg(p2); EStr(" = load.ptr "); EReg(p);
      EStr(", align "); EInt(TypeAlign(addrtyp)); ELn;
      p := p2;
    END;
    IF x.off # 0 THEN
      p2 := NewReg();
      EStr("    "); EReg(p2); EStr(" = ptr_add.iptr "); EReg(p);
      EStr(", "); EInt(x.off); EStr(" [inbounds]"); ELn;
      p := p2;
    END;
    RETURN p
  END EmitAddr;

  PROCEDURE EmitTypedZero(t: StrPtr): LONGINT;
    VAR bt: StrPtr;
        r: LONGINT;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    EnsureOpenBlock;
    r := NewReg();
    IF (t = NIL) OR (t = notyp) THEN
      EStr("    "); EReg(r); EStr(" = const.i32 0"); ELn;
      RETURN r
    END;
    bt := BaseTyp(t);
    IF IsPtrLike(bt) OR (bt^.form = Record) OR (bt^.form = Array) THEN
      EStr("    "); EReg(r); EStr(" = const.ptr null"); ELn;
    ELSIF bt^.form = Real THEN
      EStr("    "); EReg(r); EStr(" = const.f32 0.0"); ELn;
    ELSIF bt^.form = LongReal THEN
      EStr("    "); EReg(r); EStr(" = const.f64 0.0"); ELn;
    ELSE
      PirTypeName(bt, ty);
      EStr("    "); EReg(r); EStr(" = const."); EStr(ty); EStr(" 0"); ELn;
    END;
    RETURN r
  END EmitTypedZero;

  PROCEDURE EmitRangeTrap(v: LONGINT; min, max: INTEGER);
    VAR adj, bad, span: LONGINT;
  BEGIN
    IF max < min THEN
      EStr("    trap_if 1"); ELn;
    ELSIF min = 0 THEN
      bad := NewReg();
      EStr("    "); EReg(bad); EStr(" = cmp_gt_u.i32 "); EReg(v); EStr(", "); EInt(max); ELn;
      EStr("    trap_if "); EReg(bad); ELn;
    ELSE
      adj := NewReg();
      EStr("    "); EReg(adj); EStr(" = sub.i32 "); EReg(v); EStr(", "); EInt(min); ELn;
      span := LONG(max) - LONG(min);
      bad := NewReg();
      EStr("    "); EReg(bad); EStr(" = cmp_gt_u.i32 "); EReg(adj); EStr(", "); ELong(span); ELn;
      EStr("    trap_if "); EReg(bad); ELn;
    END;
  END EmitRangeTrap;

  PROCEDURE LoadVal(VAR x: Item): LONGINT;
    VAR r, p, p2: LONGINT;
        bt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
        al: INTEGER;
  BEGIN
    EnsureOpenBlock;
    IF x.mode = regMd THEN
      RETURN x.reg
    ELSIF x.mode = cocMd THEN
      (* Already materialized as i8 in x.reg *)
      x.mode := regMd;
      RETURN x.reg
    ELSIF x.mode = conMd THEN
      bt := BaseTyp(x.typ);
      r := NewReg();
      IF bt^.form = String THEN
        EStr("    "); EReg(r); EStr(" = addr @__str_"); EInt(x.val.D0); ELn;
      ELSIF IsPtrLike(bt) THEN
        IF x.val.D = 0D THEN
          EStr("    "); EReg(r); EStr(" = const.ptr null"); ELn;
        ELSE
          p := NewReg();
          EStr("    "); EReg(p); EStr(" = const.i32 "); ELong(x.val.D); ELn;
          p2 := NewReg();
          EStr("    "); EReg(p2); EStr(" = icvt_u.iptr "); EReg(p); ELn;
          EStr("    "); EReg(r); EStr(" = inttoptr.ptr "); EReg(p2); ELn;
        END;
      ELSIF bt^.form = Real THEN
        EStr("    "); EReg(r); EStr(" = const.f32 "); EReal(x.val.R); ELn;
      ELSIF bt^.form = LongReal THEN
        EStr("    "); EReg(r); EStr(" = const.f64 "); ELongReal(x.val.X); ELn;
      ELSE
        PirTypeName(bt, ty);
        EStr("    "); EReg(r); EStr(" = const."); EStr(ty); ECh(" ");
        ELong(LongVal(x)); ELn;
      END;
      x.mode := regMd; x.reg := r;
      RETURN r
    ELSIF x.mode = procMd THEN
      r := EmitAddr(x);
      x.mode := regMd; x.reg := r; x.typ := proctyp;
      RETURN r
    ELSIF x.mode = varMd THEN
      p := EmitAddr(x);
      bt := BaseTyp(x.typ);
      PirTypeName(bt, ty);
      al := TypeAlign(bt);
      IF al < 1 THEN al := 1 END;
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = load."); EStr(ty); ECh(" ");
      EReg(p); EStr(", align "); EInt(al); ELn;
      x.mode := regMd; x.reg := r;
      RETURN r
    ELSE
      IF x.mode = typMd THEN Mark(104)
      ELSIF x.mode = codMd THEN Mark(105)
      END;
      r := EmitTypedZero(x.typ);
      x.mode := regMd; x.reg := r;
      RETURN r
    END;
  END LoadVal;

  PROCEDURE EmitCast(reg: LONGINT; srcTyp, dstTyp: StrPtr): LONGINT;
    VAR sf, df: StrForm;
        sb, db: StrPtr;
        sw, dw: INTEGER;
        r, tmp, tmp2: LONGINT;
        sty, dty: ARRAY [0..15] OF CHAR;
        isSigned: BOOLEAN;
  BEGIN
    EnsureOpenBlock;
    sb := BaseTyp(srcTyp); db := BaseTyp(dstTyp);
    sf := sb^.form; df := db^.form;
    IF sf = df THEN RETURN reg END;
    (* Pointer-like to pointer-like is a no-op in PIR *)
    IF IsPtrLike(sb) & IsPtrLike(db) THEN RETURN reg END;

    (* Normalize any non-BOOLEAN source to canonical PIR boolean i8 (0 or 1) *)
    IF df = Bool THEN
      r := NewReg();
      IF IsPtrLike(sb) THEN
        EStr("    "); EReg(r); EStr(" = cmp_ne.ptr "); EReg(reg); EStr(", null"); ELn;
      ELSIF (sf = Real) OR (sf = LongReal) THEN
        PirTypeName(sb, sty);
        EStr("    "); EReg(r); EStr(" = fcmp_une."); EStr(sty); ECh(" ");
        EReg(reg); EStr(", 0.0"); ELn;
      ELSE
        PirTypeName(sb, sty);
        EStr("    "); EReg(r); EStr(" = cmp_ne."); EStr(sty); ECh(" ");
        EReg(reg); EStr(", 0"); ELn;
      END;
      RETURN r
    END;

    PirTypeName(db, dty);
    (* Float <-> Float *)
    IF (sf = Real) & (df = LongReal) THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = fpext.f64 "); EReg(reg); ELn;
      RETURN r
    ELSIF (sf = LongReal) & (df = Real) THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = fptrunc.f32 "); EReg(reg); ELn;
      RETURN r
    END;

    (* Pointer <-> Non-Pointer *)
    IF IsPtrLike(sb) & NOT IsPtrLike(db) THEN
      IF (df = Real) OR (df = LongReal) THEN
        tmp := NewReg();
        EStr("    "); EReg(tmp); EStr(" = ptrtoint.iptr "); EReg(reg); ELn;
        tmp2 := NewReg();
        IF df = Real THEN
          EStr("    "); EReg(tmp2); EStr(" = icvt_u.i32 "); EReg(tmp); ELn;
        ELSE
          EStr("    "); EReg(tmp2); EStr(" = icvt_u.i64 "); EReg(tmp); ELn;
        END;
        r := NewReg();
        EStr("    "); EReg(r); EStr(" = bitcast."); EStr(dty); ECh(" "); EReg(tmp2); ELn;
        RETURN r
      ELSIF BitWidth(db) < 32 THEN
        tmp := NewReg();
        EStr("    "); EReg(tmp); EStr(" = ptrtoint.iptr "); EReg(reg); ELn;
        r := NewReg();
        EStr("    "); EReg(r); EStr(" = icvt_u."); EStr(dty); ECh(" "); EReg(tmp); ELn;
        RETURN r
      ELSE
        r := NewReg();
        EStr("    "); EReg(r); EStr(" = ptrtoint."); EStr(dty); ECh(" "); EReg(reg); ELn;
        RETURN r
      END;
    ELSIF NOT IsPtrLike(sb) & IsPtrLike(db) THEN
      IF (sf = Real) OR (sf = LongReal) THEN
        tmp2 := NewReg();
        IF sf = Real THEN
          EStr("    "); EReg(tmp2); EStr(" = bitcast.i32 "); EReg(reg); ELn;
        ELSE
          EStr("    "); EReg(tmp2); EStr(" = bitcast.i64 "); EReg(reg); ELn;
        END;
        tmp := NewReg();
        EStr("    "); EReg(tmp); EStr(" = icvt_u.iptr "); EReg(tmp2); ELn;
      ELSE
        tmp := NewReg();
        isSigned := (sf = Int) OR (sf = Double);
        IF (srcTyp^.form = Range) & (srcTyp^.min >= 0) THEN isSigned := FALSE END;
        IF isSigned THEN
          EStr("    "); EReg(tmp); EStr(" = icvt_s.iptr "); EReg(reg); ELn;
        ELSE
          EStr("    "); EReg(tmp); EStr(" = icvt_u.iptr "); EReg(reg); ELn;
        END;
      END;
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = inttoptr.ptr "); EReg(tmp); ELn;
      RETURN r
    END;

    (* Float <-> Int *)
    IF (sf = Real) OR (sf = LongReal) THEN
      IF ((sf = Real) & (BitWidth(db) = 32)) OR ((sf = LongReal) & (BitWidth(db) = 64)) THEN
        r := NewReg();
        EStr("    "); EReg(r); EStr(" = bitcast."); EStr(dty); ECh(" "); EReg(reg); ELn;
        RETURN r
      ELSE
        isSigned := (df = Int) OR (df = Double);
        IF (dstTyp^.form = Range) & (dstTyp^.min >= 0) THEN isSigned := FALSE END;
        r := NewReg();
        IF isSigned THEN
          EStr("    "); EReg(r); EStr(" = fptosi."); EStr(dty); ECh(" "); EReg(reg); ELn;
        ELSE
          EStr("    "); EReg(r); EStr(" = fptoui."); EStr(dty); ECh(" "); EReg(reg); ELn;
        END;
        RETURN r
      END;
    ELSIF (df = Real) OR (df = LongReal) THEN
      IF ((df = Real) & (BitWidth(sb) = 32)) OR ((df = LongReal) & (BitWidth(sb) = 64)) THEN
        r := NewReg();
        EStr("    "); EReg(r); EStr(" = bitcast."); EStr(dty); ECh(" "); EReg(reg); ELn;
        RETURN r
      ELSE
        isSigned := (sf = Int) OR (sf = Double);
        IF (srcTyp^.form = Range) & (srcTyp^.min >= 0) THEN isSigned := FALSE END;
        r := NewReg();
        IF isSigned THEN
          EStr("    "); EReg(r); EStr(" = sitofp."); EStr(dty); ECh(" "); EReg(reg); ELn;
        ELSE
          EStr("    "); EReg(r); EStr(" = uitofp."); EStr(dty); ECh(" "); EReg(reg); ELn;
        END;
        RETURN r
      END;
    END;

    (* Int <-> Int *)
    sw := BitWidth(sb); dw := BitWidth(db);
    IF sw = dw THEN RETURN reg END;
    r := NewReg();
    IF dw < sw THEN
      EStr("    "); EReg(r); EStr(" = trunc."); EStr(dty); ECh(" "); EReg(reg); ELn;
    ELSE
      isSigned := (sf = Int) OR (sf = Double);
      IF (srcTyp^.form = Range) & (srcTyp^.min >= 0) THEN isSigned := FALSE END;
      IF isSigned THEN
        EStr("    "); EReg(r); EStr(" = sext."); EStr(dty); ECh(" "); EReg(reg); ELn;
      ELSE
        EStr("    "); EReg(r); EStr(" = zext."); EStr(dty); ECh(" "); EReg(reg); ELn;
      END;
    END;
    RETURN r
  END EmitCast;

  PROCEDURE LoadI32(VAR x: Item): LONGINT;
    VAR r: LONGINT;
        bt: StrPtr;
  BEGIN
    r := LoadVal(x);
    bt := BaseTyp(x.typ);
    IF (bt^.form = Double) OR (bt^.form = LWord) THEN RETURN r END;
    RETURN EmitCast(r, x.typ, dbltyp)
  END LoadI32;

  PROCEDURE LoadIptr(VAR x: Item): LONGINT;
    VAR r, r2: LONGINT;
        bt: StrPtr;
  BEGIN
    r := LoadVal(x);
    bt := BaseTyp(x.typ);
    IF IsPtrLike(bt) THEN
      r2 := NewReg();
      EStr("    "); EReg(r2); EStr(" = ptrtoint.iptr "); EReg(r); ELn;
      RETURN r2
    END;
    r2 := NewReg();
    IF SignedT(x) THEN
      EStr("    "); EReg(r2); EStr(" = icvt_s.iptr "); EReg(r); ELn;
    ELSE
      EStr("    "); EReg(r2); EStr(" = icvt_u.iptr "); EReg(r); ELn;
    END;
    RETURN r2
  END LoadIptr;

  PROCEDURE LoadBool(VAR x: Item): LONGINT;
    VAR r: LONGINT;
        bt: StrPtr;
  BEGIN
    r := LoadVal(x);
    bt := BaseTyp(x.typ);
    IF bt^.form = Bool THEN RETURN r END;
    RETURN EmitCast(r, x.typ, booltyp)
  END LoadBool;

  (* ---- Memory Transfers ---- *)

  PROCEDURE Move(VAR src, dst: Item);
    VAR v, dp, sp: LONGINT;
        st, dt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
        al, sal: INTEGER;
  BEGIN
    EnsureOpenBlock;
    st := BaseTyp(src.typ);
    dt := BaseTyp(dst.typ);
    PirTypeName(dt, ty);
    IF ((st^.form = Record) OR (st^.form = Array)) &
       (dt^.form # Record) & (dt^.form # Array) &
       (src.typ^.size = dst.typ^.size) THEN
      sp := EmitAddr(src);
      sal := TypeAlign(src.typ);
      IF sal < 1 THEN sal := 1 END;
      v := NewReg();
      EStr("    "); EReg(v); EStr(" = load."); EStr(ty); ECh(" ");
      EReg(sp); EStr(", align "); EInt(sal); ELn;
    ELSE
      v := LoadVal(src);
      v := EmitCast(v, src.typ, dst.typ);
    END;
    dp := EmitAddr(dst);
    al := TypeAlign(dt);
    IF al < 1 THEN al := 1 END;
    EStr("    store."); EStr(ty); ECh(" "); EReg(v); EStr(", ");
    EReg(dp); EStr(", align "); EInt(al); ELn;
  END Move;

  PROCEDURE MoveBlock(VAR src, dst: Item; sz: INTEGER; isstring: BOOLEAN);
    VAR sp, dp, lenR, zp: LONGINT;
        copyLen: INTEGER;
  BEGIN
    EnsureOpenBlock;
    sp := EmitAddr(src);
    dp := EmitAddr(dst);
    IF isstring & (src.mode = conMd) & (src.typ^.form = String) THEN
      copyLen := src.val.D1; (* includes 0C unless len=1 *)
      IF copyLen > sz THEN copyLen := sz END;
      IF copyLen > 0 THEN
        lenR := NewReg();
        EStr("    "); EReg(lenR); EStr(" = const.iptr "); EInt(copyLen); ELn;
        EStr("    memcpy "); EReg(dp); EStr(", "); EReg(sp); EStr(", ");
        EReg(lenR); EStr(", align 1"); ELn;
      END;
      IF (src.val.D1 = 1) & (copyLen < sz) THEN
        zp := NewReg();
        EStr("    "); EReg(zp); EStr(" = ptr_add.iptr "); EReg(dp);
        EStr(", "); EInt(copyLen); EStr(" [inbounds]"); ELn;
        EStr("    store.i8 0, "); EReg(zp); EStr(", align 1"); ELn;
      END;
    ELSIF sz > 0 THEN
      lenR := NewReg();
      EStr("    "); EReg(lenR); EStr(" = const.iptr "); EInt(sz); ELn;
      EStr("    memmove "); EReg(dp); EStr(", "); EReg(sp); EStr(", ");
      EReg(lenR); EStr(", align 1"); ELn;
    END;
  END MoveBlock;

  PROCEDURE LoadAdr(VAR x: Item);
    VAR p: LONGINT;
  BEGIN
    p := EmitAddr(x);
    ClearItem(x);
    x.mode := regMd;
    x.typ := addrtyp;
    x.reg := p;
  END LoadAdr;

  (* ---- Unary Operations ---- *)

  PROCEDURE Neg1(VAR x: Item);
    VAR v, r: LONGINT;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    EnsureOpenBlock;
    v := LoadVal(x);
    PirTypeName(x.typ, ty);
    r := NewReg();
    IF ovflchk & SignedT(x) THEN
      EStr("    "); EReg(r); EStr(" = sub."); EStr(ty); EStr(" 0, ");
      EReg(v); EStr(" [trap_s]"); ELn;
    ELSE
      EStr("    "); EReg(r); EStr(" = neg."); EStr(ty); ECh(" "); EReg(v); ELn;
    END;
    x.mode := regMd; x.reg := r;
  END Neg1;

  PROCEDURE Abs1(VAR x: Item);
    VAR v, r, isMin: LONGINT;
        bt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    EnsureOpenBlock;
    v := LoadVal(x);
    bt := BaseTyp(x.typ);
    PirTypeName(bt, ty);
    IF ovflchk & SignedT(x) THEN
      IF bt^.form = Int THEN
        isMin := NewReg();
        EStr("    "); EReg(isMin); EStr(" = cmp_eq.i16 "); EReg(v);
        EStr(", "); EInt(MinInt); ELn;
        EStr("    trap_if "); EReg(isMin); ELn;
      ELSIF bt^.form = Double THEN
        isMin := NewReg();
        EStr("    "); EReg(isMin); EStr(" = cmp_eq.i32 "); EReg(v);
        EStr(", "); ELong(MinDouble); ELn;
        EStr("    trap_if "); EReg(isMin); ELn;
      END;
    END;
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = abs."); EStr(ty); ECh(" "); EReg(v); ELn;
    x.mode := regMd; x.reg := r;
  END Abs1;

  PROCEDURE Cap1(VAR x: Item);
    VAR v, c1, c2, inRange, upper, r: LONGINT;
  BEGIN
    EnsureOpenBlock;
    v := LoadVal(x);
    c1 := NewReg();
    EStr("    "); EReg(c1); EStr(" = cmp_ge_u.i8 "); EReg(v); EStr(", 97"); ELn;
    c2 := NewReg();
    EStr("    "); EReg(c2); EStr(" = cmp_le_u.i8 "); EReg(v); EStr(", 122"); ELn;
    inRange := NewReg();
    EStr("    "); EReg(inRange); EStr(" = and.i8 "); EReg(c1); EStr(", "); EReg(c2); ELn;
    upper := NewReg();
    EStr("    "); EReg(upper); EStr(" = sub.i8 "); EReg(v); EStr(", 32"); ELn;
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = select.i8 "); EReg(inRange); EStr(", ");
    EReg(upper); EStr(", "); EReg(v); ELn;
    x.mode := regMd; x.reg := r; x.typ := chartyp;
  END Cap1;

  PROCEDURE Com1(VAR x: Item);
    VAR v, r: LONGINT;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    EnsureOpenBlock;
    v := LoadVal(x);
    PirTypeName(x.typ, ty);
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = not."); EStr(ty); ECh(" "); EReg(v); ELn;
    x.mode := regMd; x.reg := r;
  END Com1;

  PROCEDURE Odd1(VAR x: Item);
    VAR v, a, r: LONGINT;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    EnsureOpenBlock;
    v := LoadVal(x);
    PirTypeName(x.typ, ty);
    a := NewReg();
    EStr("    "); EReg(a); EStr(" = and."); EStr(ty); ECh(" "); EReg(v); EStr(", 1"); ELn;
    IF BitWidth(x.typ) = 8 THEN
      r := a;
    ELSE
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = trunc.i8 "); EReg(a); ELn;
    END;
    x.mode := regMd; x.reg := r; x.typ := booltyp;
  END Odd1;

  PROCEDURE IncDec(VAR x, amt: Item; isInc: BOOLEAN);
    VAR dp, cur, delta, res, curI, resI, cur32, delta32, res32: LONGINT;
        bt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
        al: INTEGER;
        needWide: BOOLEAN;
  BEGIN
    EnsureOpenBlock;
    dp := EmitAddr(x);
    bt := BaseTyp(x.typ);
    IF bt^.form = Addr THEN
      cur := NewReg();
      EStr("    "); EReg(cur); EStr(" = load.ptr "); EReg(dp);
      EStr(", align "); EInt(TypeAlign(addrtyp)); ELn;
      curI := NewReg();
      EStr("    "); EReg(curI); EStr(" = ptrtoint.iptr "); EReg(cur); ELn;
      delta := LoadIptr(amt);
      resI := NewReg();
      IF isInc THEN
        EStr("    "); EReg(resI); EStr(" = add.iptr "); EReg(curI);
        EStr(", "); EReg(delta); ELn;
      ELSE
        EStr("    "); EReg(resI); EStr(" = sub.iptr "); EReg(curI);
        EStr(", "); EReg(delta); ELn;
      END;
      res := NewReg();
      EStr("    "); EReg(res); EStr(" = inttoptr.ptr "); EReg(resI); ELn;
      EStr("    store.ptr "); EReg(res); EStr(", "); EReg(dp);
      EStr(", align "); EInt(TypeAlign(addrtyp)); ELn;
      RETURN
    END;
    PirTypeName(bt, ty);
    al := TypeAlign(bt);
    IF al < 1 THEN al := 1 END;
    cur := NewReg();
    EStr("    "); EReg(cur); EStr(" = load."); EStr(ty); ECh(" ");
    EReg(dp); EStr(", align "); EInt(al); ELn;
    needWide := ((x.typ^.form = Range) & rngchk) OR
                (BitWidth(amt.typ) > BitWidth(bt)) OR
                (ovflchk & SignedT(x));
    IF needWide THEN
      cur32 := EmitCast(cur, x.typ, dbltyp);
      delta32 := LoadI32(amt);
      res32 := NewReg();
      IF isInc THEN
        EStr("    "); EReg(res32); EStr(" = add.i32 "); EReg(cur32);
        EStr(", "); EReg(delta32);
      ELSE
        EStr("    "); EReg(res32); EStr(" = sub.i32 "); EReg(cur32);
        EStr(", "); EReg(delta32);
      END;
      IF ovflchk & (bt^.form # LWord) THEN
        EStr(" [trap_s]");
      END;
      ELn;
      IF (x.typ^.form = Range) & rngchk THEN
        EmitRangeTrap(res32, x.typ^.min, x.typ^.max);
      ELSIF ovflchk & SignedT(x) & (bt^.form = Int) THEN
        EmitRangeTrap(res32, MinInt, MaxInt);
      END;
      res := EmitCast(res32, dbltyp, bt);
    ELSE
      delta := LoadVal(amt);
      delta := EmitCast(delta, amt.typ, bt);
      res := NewReg();
      IF isInc THEN
        EStr("    "); EReg(res); EStr(" = add."); EStr(ty); ECh(" ");
        EReg(cur); EStr(", "); EReg(delta); ELn;
      ELSE
        EStr("    "); EReg(res); EStr(" = sub."); EStr(ty); ECh(" ");
        EReg(cur); EStr(", "); EReg(delta); ELn;
      END;
    END;
    EStr("    store."); EStr(ty); ECh(" "); EReg(res); EStr(", ");
    EReg(dp); EStr(", align "); EInt(al); ELn;
  END IncDec;

  PROCEDURE FMonad(op: Standard; VAR x: Item);
    VAR v, r, fl: LONGINT;
        bt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    EnsureOpenBlock;
    v := LoadVal(x);
    bt := BaseTyp(x.typ);
    PirTypeName(bt, ty);
    r := NewReg();
    CASE op OF
      NonStand: (* unary negation *)
        EStr("    "); EReg(r); EStr(" = fneg."); EStr(ty); ECh(" "); EReg(v); ELn;
    | Abs:
        EStr("    "); EReg(r); EStr(" = fabs."); EStr(ty); ECh(" "); EReg(v); ELn;
    | Sqrt:
        EStr("    "); EReg(r); EStr(" = fsqrt."); EStr(ty); ECh(" "); EReg(v); ELn;
    | Float:
        EStr("    "); EReg(r); EStr(" = sitofp.f32 "); EReg(v); ELn;
        x.typ := realtyp;
    | FloatD:
        EStr("    "); EReg(r); EStr(" = sitofp.f64 "); EReg(v); ELn;
        x.typ := lrltyp;
    | Long:
        EStr("    "); EReg(r); EStr(" = fpext.f64 "); EReg(v); ELn;
        x.typ := lrltyp;
    | Short:
        EStr("    "); EReg(r); EStr(" = fptrunc.f32 "); EReg(v); ELn;
        x.typ := realtyp;
    | Trunc:
        EStr("    "); EReg(r); EStr(" = fptosi.i16 "); EReg(v); ELn;
        x.typ := inttyp;
    | TruncD:
        EStr("    "); EReg(r); EStr(" = fptosi.i32 "); EReg(v); ELn;
        x.typ := dbltyp;
    | Entier:
        fl := NewReg();
        EStr("    "); EReg(fl); EStr(" = floor."); EStr(ty); ECh(" "); EReg(v); ELn;
        EStr("    "); EReg(r); EStr(" = fptosi.i32 "); EReg(fl); ELn;
        x.typ := dbltyp;
    | Round:
        fl := NewReg();
        EStr("    "); EReg(fl); EStr(" = round."); EStr(ty); ECh(" "); EReg(v); ELn;
        EStr("    "); EReg(r); EStr(" = fptosi.i32 "); EReg(fl); ELn;
        x.typ := dbltyp;
    ELSE
      EStr("    "); EReg(r); EStr(" = const.f32 0.0"); ELn;
    END;
    x.mode := regMd; x.reg := r;
  END FMonad;

  (* ---- Binary Operations ---- *)

  PROCEDURE EmitBinInt(opName: ARRAY OF CHAR; VAR x, y: Item; useFlag: BOOLEAN);
    VAR vx, vy, r, xi, yi, ri: LONGINT;
        bt, yt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    EnsureOpenBlock;
    bt := BaseTyp(x.typ);
    yt := BaseTyp(y.typ);
    IF IsPtrLike(bt) OR IsPtrLike(yt) THEN
      xi := LoadIptr(x);
      yi := LoadIptr(y);
      ri := NewReg();
      EStr("    "); EReg(ri); EStr(" = "); EStr(opName); EStr(".iptr ");
      EReg(xi); EStr(", "); EReg(yi);
      ELn;
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = inttoptr.ptr "); EReg(ri); ELn;
      x.mode := regMd; x.reg := r;
      IF ((bt^.form # Addr) & (yt^.form = Addr)) OR NOT IsPtrLike(bt) THEN
        x.typ := addrtyp;
      END;
      RETURN
    END;
    vx := LoadVal(x);
    vy := LoadVal(y);
    vy := EmitCast(vy, y.typ, bt);
    PirTypeName(bt, ty);
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = "); EStr(opName); ECh("."); EStr(ty);
    ECh(" "); EReg(vx); EStr(", "); EReg(vy);
    IF useFlag & ovflchk & SignedT(x) THEN
      EStr(" [trap_s]");
    END;
    ELn;
    x.mode := regMd; x.reg := r;
  END EmitBinInt;

  PROCEDURE Add2(VAR x, y: Item);
  BEGIN EmitBinInt("add", x, y, TRUE)
  END Add2;

  PROCEDURE Sub2(VAR x, y: Item);
  BEGIN EmitBinInt("sub", x, y, TRUE)
  END Sub2;

  PROCEDURE Mul2(VAR x, y: Item);
  BEGIN EmitBinInt("mul", x, y, TRUE)
  END Mul2;

  PROCEDURE And2(VAR x, y: Item);
  BEGIN EmitBinInt("and", x, y, FALSE)
  END And2;

  PROCEDURE Or2(VAR x, y: Item);
  BEGIN EmitBinInt("or", x, y, FALSE)
  END Or2;

  PROCEDURE Eor2(VAR x, y: Item);
  BEGIN EmitBinInt("xor", x, y, FALSE)
  END Eor2;

  PROCEDURE Pow2Exp(v: LONGINT): INTEGER;
    VAR k: INTEGER;
  BEGIN
    IF v <= 0D THEN RETURN -1 END;
    k := 0;
    WHILE (v MOD 2D) = 0D DO
      v := v DIV 2D;
      INC(k);
    END;
    IF v = 1D THEN RETURN k ELSE RETURN -1 END;
  END Pow2Exp;

  PROCEDURE Div2(VAR x, y: Item);
    VAR vx, vy, q, rem, rnz, xb, neg, adj, qm1, res, cv: LONGINT;
        bt, yt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
        isUnsigned: BOOLEAN;
        k: INTEGER;
  BEGIN
    EnsureOpenBlock;
    bt := BaseTyp(x.typ);
    yt := BaseTyp(y.typ);
    vx := LoadVal(x);
    PirTypeName(bt, ty);
    isUnsigned := (bt^.form = LWord) OR (bt^.form = Word) OR (bt^.form = Byte);
    IF (y.mode = conMd) & (yt^.form = bt^.form) THEN
      cv := LongVal(y);
      IF isUnsigned & (bt^.form = LWord) & (cv = MinDouble) THEN
        k := 31;
      ELSE
        k := Pow2Exp(cv);
      END;
      IF k >= 0 THEN
        IF k = 0 THEN
          x.mode := regMd; x.reg := vx;
          RETURN
        END;
        q := NewReg();
        EStr("    "); EReg(q);
        IF isUnsigned THEN EStr(" = shr.") ELSE EStr(" = sar.") END;
        EStr(ty); ECh(" "); EReg(vx); EStr(", "); EInt(k); ELn;
        x.mode := regMd; x.reg := q;
        RETURN
      ELSIF cv > 0D THEN
        IF isUnsigned THEN
          q := NewReg();
          EStr("    "); EReg(q); EStr(" = div_u."); EStr(ty); ECh(" ");
          EReg(vx); EStr(", "); ELong(cv); EStr(" [unsafe]"); ELn;
          x.mode := regMd; x.reg := q;
          RETURN
        END;
        (* Exact PIM4 floored division for positive constant divisor cv > 0 *)
        q := NewReg();
        EStr("    "); EReg(q); EStr(" = div_s."); EStr(ty); ECh(" ");
        EReg(vx); EStr(", "); ELong(cv); EStr(" [unsafe]"); ELn;
        rem := NewReg();
        EStr("    "); EReg(rem); EStr(" = rem_s."); EStr(ty); ECh(" ");
        EReg(vx); EStr(", "); ELong(cv); EStr(" [unsafe]"); ELn;
        adj := NewReg();
        EStr("    "); EReg(adj); EStr(" = cmp_lt_s."); EStr(ty); ECh(" ");
        EReg(rem); EStr(", 0"); ELn;
        qm1 := NewReg();
        EStr("    "); EReg(qm1); EStr(" = sub."); EStr(ty); ECh(" ");
        EReg(q); EStr(", 1"); ELn;
        res := NewReg();
        EStr("    "); EReg(res); EStr(" = select."); EStr(ty); ECh(" ");
        EReg(adj); EStr(", "); EReg(qm1); EStr(", "); EReg(q); ELn;
        x.mode := regMd; x.reg := res;
        RETURN
      END;
    END;
    vy := LoadVal(y);
    vy := EmitCast(vy, y.typ, bt);
    IF isUnsigned THEN
      q := NewReg();
      EStr("    "); EReg(q); EStr(" = div_u."); EStr(ty); ECh(" ");
      EReg(vx); EStr(", "); EReg(vy); ELn;
      x.mode := regMd; x.reg := q;
      RETURN
    END;
    (* Exact PIM4 floored division: adjust when rem != 0 and (rem ^ vy) < 0 *)
    q := NewReg();
    EStr("    "); EReg(q); EStr(" = div_s."); EStr(ty); ECh(" ");
    EReg(vx); EStr(", "); EReg(vy); ELn;
    rem := NewReg();
    EStr("    "); EReg(rem); EStr(" = rem_s."); EStr(ty); ECh(" ");
    EReg(vx); EStr(", "); EReg(vy); ELn;
    rnz := NewReg();
    EStr("    "); EReg(rnz); EStr(" = cmp_ne."); EStr(ty); ECh(" ");
    EReg(rem); EStr(", 0"); ELn;
    xb := NewReg();
    EStr("    "); EReg(xb); EStr(" = xor."); EStr(ty); ECh(" ");
    EReg(rem); EStr(", "); EReg(vy); ELn;
    neg := NewReg();
    EStr("    "); EReg(neg); EStr(" = cmp_lt_s."); EStr(ty); ECh(" ");
    EReg(xb); EStr(", 0"); ELn;
    adj := NewReg();
    EStr("    "); EReg(adj); EStr(" = and.i8 "); EReg(rnz); EStr(", "); EReg(neg); ELn;
    qm1 := NewReg();
    EStr("    "); EReg(qm1); EStr(" = sub."); EStr(ty); ECh(" ");
    EReg(q); EStr(", 1"); ELn;
    res := NewReg();
    EStr("    "); EReg(res); EStr(" = select."); EStr(ty); ECh(" ");
    EReg(adj); EStr(", "); EReg(qm1); EStr(", "); EReg(q); ELn;
    x.mode := regMd; x.reg := res;
  END Div2;

  PROCEDURE Mod2(VAR x, y: Item);
    VAR vx, vy, rem, rnz, xb, neg, adj, rpb, res, cv, mask: LONGINT;
        bt, yt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
        isUnsigned: BOOLEAN;
        k: INTEGER;
  BEGIN
    EnsureOpenBlock;
    bt := BaseTyp(x.typ);
    yt := BaseTyp(y.typ);
    vx := LoadVal(x);
    PirTypeName(bt, ty);
    isUnsigned := (bt^.form = LWord) OR (bt^.form = Word) OR (bt^.form = Byte);
    IF (y.mode = conMd) & (yt^.form = bt^.form) THEN
      cv := LongVal(y);
      IF isUnsigned & (bt^.form = LWord) & (cv = MinDouble) THEN
        k := 31;
      ELSE
        k := Pow2Exp(cv);
      END;
      IF k >= 0 THEN
        rem := NewReg();
        IF k = 0 THEN
          EStr("    "); EReg(rem); EStr(" = const."); EStr(ty); EStr(" 0"); ELn;
        ELSE
          IF k = 31 THEN mask := MaxDouble ELSE mask := cv - 1D END;
          EStr("    "); EReg(rem); EStr(" = and."); EStr(ty); ECh(" ");
          EReg(vx); EStr(", "); ELong(mask); ELn;
        END;
        x.mode := regMd; x.reg := rem;
        RETURN
      ELSIF cv > 0D THEN
        IF isUnsigned THEN
          rem := NewReg();
          EStr("    "); EReg(rem); EStr(" = rem_u."); EStr(ty); ECh(" ");
          EReg(vx); EStr(", "); ELong(cv); EStr(" [unsafe]"); ELn;
          x.mode := regMd; x.reg := rem;
          RETURN
        END;
        (* Exact PIM4 floored MOD for positive constant divisor cv > 0 *)
        rem := NewReg();
        EStr("    "); EReg(rem); EStr(" = rem_s."); EStr(ty); ECh(" ");
        EReg(vx); EStr(", "); ELong(cv); EStr(" [unsafe]"); ELn;
        adj := NewReg();
        EStr("    "); EReg(adj); EStr(" = cmp_lt_s."); EStr(ty); ECh(" ");
        EReg(rem); EStr(", 0"); ELn;
        rpb := NewReg();
        EStr("    "); EReg(rpb); EStr(" = add."); EStr(ty); ECh(" ");
        EReg(rem); EStr(", "); ELong(cv); ELn;
        res := NewReg();
        EStr("    "); EReg(res); EStr(" = select."); EStr(ty); ECh(" ");
        EReg(adj); EStr(", "); EReg(rpb); EStr(", "); EReg(rem); ELn;
        x.mode := regMd; x.reg := res;
        RETURN
      END;
    END;
    vy := LoadVal(y);
    vy := EmitCast(vy, y.typ, bt);
    IF isUnsigned THEN
      rem := NewReg();
      EStr("    "); EReg(rem); EStr(" = rem_u."); EStr(ty); ECh(" ");
      EReg(vx); EStr(", "); EReg(vy); ELn;
      x.mode := regMd; x.reg := rem;
      RETURN
    END;
    (* Exact PIM4 floored MOD: 0 <= (a MOD b) < b for b > 0 *)
    rem := NewReg();
    EStr("    "); EReg(rem); EStr(" = rem_s."); EStr(ty); ECh(" ");
    EReg(vx); EStr(", "); EReg(vy); ELn;
    rnz := NewReg();
    EStr("    "); EReg(rnz); EStr(" = cmp_ne."); EStr(ty); ECh(" ");
    EReg(rem); EStr(", 0"); ELn;
    xb := NewReg();
    EStr("    "); EReg(xb); EStr(" = xor."); EStr(ty); ECh(" ");
    EReg(rem); EStr(", "); EReg(vy); ELn;
    neg := NewReg();
    EStr("    "); EReg(neg); EStr(" = cmp_lt_s."); EStr(ty); ECh(" ");
    EReg(xb); EStr(", 0"); ELn;
    adj := NewReg();
    EStr("    "); EReg(adj); EStr(" = and.i8 "); EReg(rnz); EStr(", "); EReg(neg); ELn;
    rpb := NewReg();
    EStr("    "); EReg(rpb); EStr(" = add."); EStr(ty); ECh(" ");
    EReg(rem); EStr(", "); EReg(vy); ELn;
    res := NewReg();
    EStr("    "); EReg(res); EStr(" = select."); EStr(ty); ECh(" ");
    EReg(adj); EStr(", "); EReg(rpb); EStr(", "); EReg(rem); ELn;
    x.mode := regMd; x.reg := res;
  END Mod2;

  PROCEDURE In2(VAR x, y: Item);
    (* x IN y -> i8 boolean: (0 <= x < 16) AND (((y >> x) & 1) != 0) *)
    VAR vx, vy, inlo, inhi, inok, sh, bit, is1, res: LONGINT;
  BEGIN
    EnsureOpenBlock;
    vx := LoadI32(x);
    vy := LoadVal(y); (* i16 set *)
    inlo := NewReg();
    EStr("    "); EReg(inlo); EStr(" = cmp_ge_s.i32 "); EReg(vx); EStr(", 0"); ELn;
    inhi := NewReg();
    EStr("    "); EReg(inhi); EStr(" = cmp_lt_s.i32 "); EReg(vx); EStr(", 16"); ELn;
    inok := NewReg();
    EStr("    "); EReg(inok); EStr(" = and.i8 "); EReg(inlo); EStr(", "); EReg(inhi); ELn;
    sh := NewReg();
    EStr("    "); EReg(sh); EStr(" = trunc.i16 "); EReg(vx); ELn;
    bit := NewReg();
    EStr("    "); EReg(bit); EStr(" = shr.i16 "); EReg(vy); EStr(", "); EReg(sh); ELn;
    is1 := NewReg();
    EStr("    "); EReg(is1); EStr(" = and.i16 "); EReg(bit); EStr(", 1"); ELn;
    res := NewReg();
    EStr("    "); EReg(res); EStr(" = cmp_ne.i16 "); EReg(is1); EStr(", 0"); ELn;
    vx := NewReg();
    EStr("    "); EReg(vx); EStr(" = and.i8 "); EReg(inok); EStr(", "); EReg(res); ELn;
    x.mode := regMd; x.reg := vx; x.typ := booltyp;
  END In2;

  PROCEDURE Shi2(VAR x, y: Item; shiftop: ShiType);
    VAR vx, vy, r: LONGINT;
        bt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    EnsureOpenBlock;
    bt := BaseTyp(x.typ);
    vx := LoadVal(x);
    vy := LoadVal(y);
    vy := EmitCast(vy, y.typ, bt);
    PirTypeName(bt, ty);
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = ");
    CASE shiftop OF
      Asl, Lsl: EStr("shl.")
    | Asr:      EStr("sar.")
    | Lsr:      EStr("shr.")
    | Rol:      EStr("rotl.")
    | Ror:      EStr("rotr.")
    END;
    EStr(ty); ECh(" "); EReg(vx); EStr(", "); EReg(vy);
    ELn;
    x.mode := regMd; x.reg := r;
  END Shi2;

  PROCEDURE Ash2(VAR x, y: Item; shiftop: ShiType);
    (* Signed shift amount: positive = left, negative = right *)
    VAR vx, amt32, neg, negAmt32, absAmt32, over, shAmt: LONGINT;
        rL, rR, rShift, rSign, rOver, r, rPtr: LONGINT;
        bt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
        w: INTEGER;
        isPtr: BOOLEAN;
  BEGIN
    EnsureOpenBlock;
    bt := BaseTyp(x.typ);
    isPtr := IsPtrLike(bt);
    IF isPtr THEN
      vx := LoadIptr(x);
      ty[0] := "i"; ty[1] := "p"; ty[2] := "t"; ty[3] := "r"; ty[4] := 0C;
      w := PtrSize * 8;
    ELSE
      vx := LoadVal(x);
      PirTypeName(bt, ty);
      w := BitWidth(bt);
    END;
    amt32 := LoadI32(y);
    neg := NewReg();
    EStr("    "); EReg(neg); EStr(" = cmp_lt_s.i32 "); EReg(amt32); EStr(", 0"); ELn;
    negAmt32 := NewReg();
    EStr("    "); EReg(negAmt32); EStr(" = neg.i32 "); EReg(amt32); ELn;
    absAmt32 := NewReg();
    EStr("    "); EReg(absAmt32); EStr(" = select.i32 "); EReg(neg);
    EStr(", "); EReg(negAmt32); EStr(", "); EReg(amt32); ELn;
    IF isPtr THEN
      shAmt := NewReg();
      EStr("    "); EReg(shAmt); EStr(" = icvt_u.iptr "); EReg(absAmt32); ELn;
    ELSIF w = 32 THEN
      shAmt := absAmt32;
    ELSE
      shAmt := NewReg();
      EStr("    "); EReg(shAmt); EStr(" = trunc."); EStr(ty); ECh(" "); EReg(absAmt32); ELn;
    END;
    rL := NewReg();
    rR := NewReg();
    IF shiftop = Asl THEN
      over := NewReg();
      EStr("    "); EReg(over); EStr(" = cmp_ge_u.i32 "); EReg(absAmt32);
      EStr(", "); EInt(w); ELn;
      EStr("    "); EReg(rL); EStr(" = shl."); EStr(ty); ECh(" "); EReg(vx); EStr(", "); EReg(shAmt); ELn;
      EStr("    "); EReg(rR); EStr(" = sar."); EStr(ty); ECh(" "); EReg(vx); EStr(", "); EReg(shAmt); ELn;
      rShift := NewReg();
      EStr("    "); EReg(rShift); EStr(" = select."); EStr(ty); ECh(" ");
      EReg(neg); EStr(", "); EReg(rR); EStr(", "); EReg(rL); ELn;
      rSign := NewReg();
      EStr("    "); EReg(rSign); EStr(" = sar."); EStr(ty); ECh(" "); EReg(vx);
      EStr(", "); EInt(w - 1); ELn;
      rOver := NewReg();
      EStr("    "); EReg(rOver); EStr(" = select."); EStr(ty); ECh(" ");
      EReg(neg); EStr(", "); EReg(rSign); EStr(", 0"); ELn;
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = select."); EStr(ty); ECh(" ");
      EReg(over); EStr(", "); EReg(rOver); EStr(", "); EReg(rShift); ELn;
    ELSIF shiftop = Lsl THEN
      over := NewReg();
      EStr("    "); EReg(over); EStr(" = cmp_ge_u.i32 "); EReg(absAmt32);
      EStr(", "); EInt(w); ELn;
      EStr("    "); EReg(rL); EStr(" = shl."); EStr(ty); ECh(" "); EReg(vx); EStr(", "); EReg(shAmt); ELn;
      EStr("    "); EReg(rR); EStr(" = shr."); EStr(ty); ECh(" "); EReg(vx); EStr(", "); EReg(shAmt); ELn;
      rShift := NewReg();
      EStr("    "); EReg(rShift); EStr(" = select."); EStr(ty); ECh(" ");
      EReg(neg); EStr(", "); EReg(rR); EStr(", "); EReg(rL); ELn;
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = select."); EStr(ty); ECh(" ");
      EReg(over); EStr(", 0, "); EReg(rShift); ELn;
    ELSE (* Rol / Ror *)
      EStr("    "); EReg(rL); EStr(" = rotl."); EStr(ty); ECh(" "); EReg(vx); EStr(", "); EReg(shAmt); ELn;
      EStr("    "); EReg(rR); EStr(" = rotr."); EStr(ty); ECh(" "); EReg(vx); EStr(", "); EReg(shAmt); ELn;
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = select."); EStr(ty); ECh(" ");
      EReg(neg); EStr(", "); EReg(rR); EStr(", "); EReg(rL); ELn;
    END;
    IF isPtr THEN
      rPtr := NewReg();
      EStr("    "); EReg(rPtr); EStr(" = inttoptr.ptr "); EReg(r); ELn;
      r := rPtr;
    END;
    x.mode := regMd; x.reg := r;
  END Ash2;

  PROCEDURE FDyad(op: Symbol; VAR x, y: Item);
    VAR vx, vy, r: LONGINT;
        bt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
  BEGIN
    EnsureOpenBlock;
    bt := BaseTyp(x.typ);
    vx := LoadVal(x);
    vy := LoadVal(y);
    vy := EmitCast(vy, y.typ, bt);
    PirTypeName(bt, ty);
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = ");
    CASE op OF
      plus:  EStr("fadd."); EStr(ty)
    | minus: EStr("fsub."); EStr(ty)
    | times: EStr("fmul."); EStr(ty)
    | slash: EStr("fdiv."); EStr(ty)
    | eql:   EStr("fcmp_oeq."); EStr(ty)
    | neq:   EStr("fcmp_une."); EStr(ty)
    | lss:   EStr("fcmp_olt."); EStr(ty)
    | leq:   EStr("fcmp_ole."); EStr(ty)
    | gtr:   EStr("fcmp_ogt."); EStr(ty)
    | geq:   EStr("fcmp_oge."); EStr(ty)
    ELSE     EStr("fadd."); EStr(ty)
    END;
    ECh(" "); EReg(vx); EStr(", "); EReg(vy); ELn;
    x.mode := regMd; x.reg := r;
    IF (op >= eql) & (op <= geq) THEN x.typ := booltyp END;
  END FDyad;

  PROCEDURE CmpOp(op: Symbol; VAR x, y: Item);
    VAR vx, vy, r: LONGINT;
        bt, yt: StrPtr;
        ty: ARRAY [0..15] OF CHAR;
        isSigned: BOOLEAN;
  BEGIN
    EnsureOpenBlock;
    bt := BaseTyp(x.typ);
    yt := BaseTyp(y.typ);
    vx := LoadVal(x);
    vy := LoadVal(y);
    IF IsPtrLike(yt) & NOT IsPtrLike(bt) THEN
      vx := EmitCast(vx, x.typ, yt);
      bt := yt;
    ELSE
      vy := EmitCast(vy, y.typ, bt);
    END;
    PirTypeName(bt, ty);
    isSigned := (bt^.form = Int) OR (bt^.form = Double);
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = ");
    CASE op OF
      eql: EStr("cmp_eq.")
    | neq: EStr("cmp_ne.")
    | lss: IF isSigned THEN EStr("cmp_lt_s.") ELSE EStr("cmp_lt_u.") END
    | leq: IF isSigned THEN EStr("cmp_le_s.") ELSE EStr("cmp_le_u.") END
    | gtr: IF isSigned THEN EStr("cmp_gt_s.") ELSE EStr("cmp_gt_u.") END
    | geq: IF isSigned THEN EStr("cmp_ge_s.") ELSE EStr("cmp_ge_u.") END
    ELSE   EStr("cmp_eq.")
    END;
    EStr(ty); ECh(" "); EReg(vx); EStr(", "); EReg(vy); ELn;
    x.mode := regMd; x.reg := r; x.typ := booltyp;
  END CmpOp;

  PROCEDURE SetCmpOp(op: Symbol; VAR x, y: Item);
    (* x <= y iff (x & ~y) == 0; x >= y iff (y & ~x) == 0 *)
    VAR vx, vy, nv, a, r: LONGINT;
  BEGIN
    EnsureOpenBlock;
    vx := LoadVal(x);
    vy := LoadVal(y);
    nv := NewReg();
    a := NewReg();
    r := NewReg();
    IF op = leq THEN
      EStr("    "); EReg(nv); EStr(" = not.i16 "); EReg(vy); ELn;
      EStr("    "); EReg(a); EStr(" = and.i16 "); EReg(vx); EStr(", "); EReg(nv); ELn;
    ELSE (* geq *)
      EStr("    "); EReg(nv); EStr(" = not.i16 "); EReg(vx); ELn;
      EStr("    "); EReg(a); EStr(" = and.i16 "); EReg(vy); EStr(", "); EReg(nv); ELn;
    END;
    EStr("    "); EReg(r); EStr(" = cmp_eq.i16 "); EReg(a); EStr(", 0"); ELn;
    x.mode := regMd; x.reg := r; x.typ := booltyp;
  END SetCmpOp;

  PROCEDURE ConvertTyp(functyp: StrPtr; VAR x: Item);
    VAR r, r2, sp: LONGINT;
        sb, db: StrPtr;
        sf, df: StrForm;
        al, sal, slot: INTEGER;
        dty: ARRAY [0..15] OF CHAR;
        tmp: Item;
  BEGIN
    sb := BaseTyp(x.typ);
    db := BaseTyp(functyp);
    sf := sb^.form;
    df := db^.form;
    IF (x.mode = conMd) & (SimpleC(x) OR (sf = Set)) &
       (((df >= Byte) & (df <= Double)) OR (df = Set)) THEN
      SetConInt(x, LongVal(x), functyp);
      RETURN
    END;
    IF (sf = Record) OR (sf = Array) OR (df = Record) OR (df = Array) THEN
      IF x.typ^.size # functyp^.size THEN
        Mark(238);
        r := EmitTypedZero(functyp);
        ClearItem(x);
        x.mode := regMd; x.reg := r; x.typ := functyp;
        RETURN
      END;
      IF (df = Record) OR (df = Array) THEN
        IF (x.mode = varMd) & (TypeAlign(db) <= TypeAlign(sb)) THEN
          x.typ := functyp;
          RETURN
        END;
        al := TypeAlign(sb);
        IF TypeAlign(db) > al THEN al := TypeAlign(db) END;
        slot := AllocFrame(x.typ^.size, al);
        SetLocVar(tmp, -1, slot, x.typ, FALSE, FALSE);
        IF (sf = Record) OR (sf = Array) THEN
          MoveBlock(x, tmp, x.typ^.size, FALSE);
        ELSE
          Move(x, tmp);
        END;
        x := tmp;
        x.typ := functyp;
        RETURN
      END;
      (* sf is Record or Array, df is scalar *)
      EnsureOpenBlock;
      sp := EmitAddr(x);
      sal := TypeAlign(sb);
      IF sal < 1 THEN sal := 1 END;
      PirTypeName(db, dty);
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = load."); EStr(dty); ECh(" ");
      EReg(sp); EStr(", align "); EInt(sal); ELn;
      IF df = Bool THEN
        r2 := NewReg();
        EStr("    "); EReg(r2); EStr(" = cmp_ne.i8 "); EReg(r); EStr(", 0"); ELn;
        r := r2;
      END;
      ClearItem(x);
      x.mode := regMd; x.reg := r; x.typ := functyp;
      RETURN
    END;
    r := LoadVal(x);
    r := EmitCast(r, x.typ, functyp);
    x.mode := regMd; x.reg := r; x.typ := functyp;
  END ConvertTyp;

  (* ---- Indexing & Runtime Checks ---- *)

  PROCEDURE ConIndex(VAR x: Item; inc: INTEGER);
  BEGIN
    x.obj := NIL;
    IF inc = 0 THEN RETURN END;
    IF x.indir OR x.hasPtr OR ((x.mod = 0) & (x.adr < 0)) THEN
      x.off := x.off + inc;
    ELSE
      x.adr := x.adr + inc;
    END;
  END ConIndex;

  PROCEDURE VarIndex(VAR x, y: Item; elsize: INTEGER);
    VAR base, idx, byteOff, p: LONGINT;
  BEGIN
    EnsureOpenBlock;
    base := EmitAddr(x);
    idx := LoadIptr(y);
    IF elsize # 1 THEN
      byteOff := NewReg();
      EStr("    "); EReg(byteOff); EStr(" = mul.iptr "); EReg(idx);
      EStr(", "); EInt(elsize); ELn;
    ELSE
      byteOff := idx;
    END;
    p := NewReg();
    EStr("    "); EReg(p); EStr(" = ptr_add.iptr "); EReg(base);
    EStr(", "); EReg(byteOff); EStr(" [inbounds]"); ELn;
    ClearItem(x);
    x.mode := varMd;
    x.hasPtr := TRUE;
    x.ptrReg := p;
  END VarIndex;

  PROCEDURE GetHighI32(VAR x: Item): LONGINT;
    VAR slotP, hiP, hiR: LONGINT;
        hiAlign, i: INTEGER;
  BEGIN
    EnsureOpenBlock;
    IF x.dynArr & (x.lev = curLev) & (NOT x.hasPtr) THEN
      i := 0;
      WHILE i < nDynParams DO
        IF dynAdr[i] = x.adr THEN
          hiR := NewReg();
          EStr("    "); EReg(hiR); EStr(" = copy.i32 %p"); EInt(dynIdx[i]); EStr("_hi"); ELn;
          RETURN hiR
        END;
        INC(i);
      END;
    END;
    slotP := EmitSlotAddr(x);
    hiP := NewReg();
    EStr("    "); EReg(hiP); EStr(" = ptr_add.iptr "); EReg(slotP);
    EStr(", "); EInt(PtrSize); EStr(" [inbounds]"); ELn;
    hiAlign := TypeAlign(addrtyp);
    IF hiAlign > 4 THEN hiAlign := 4 END;
    hiR := NewReg();
    EStr("    "); EReg(hiR); EStr(" = load.i32 "); EReg(hiP);
    EStr(", align "); EInt(hiAlign); ELn;
    RETURN hiR
  END GetHighI32;

  PROCEDURE GetHigh(VAR x: Item);
    VAR hi32, hi16: LONGINT;
  BEGIN
    hi32 := GetHighI32(x);
    hi16 := NewReg();
    EStr("    "); EReg(hi16); EStr(" = trunc.i16 "); EReg(hi32); ELn;
    ClearItem(x);
    x.mode := regMd;
    x.typ := inttyp;
    x.reg := hi16;
  END GetHigh;

  PROCEDURE PushForBound(obj: ObjPtr; lo, hi: LONGINT);
  BEGIN
    IF forTop < MaxForTrack THEN
      forObj[forTop] := obj;
      forLo[forTop] := lo;
      forHi[forTop] := hi;
    END;
    INC(forTop);
  END PushForBound;

  PROCEDURE PopForBound;
  BEGIN
    IF forTop > 0 THEN DEC(forTop) END;
  END PopForBound;

  PROCEDURE InForBound(VAR x: Item; min, max: LONGINT): BOOLEAN;
    VAR i, lim: INTEGER;
  BEGIN
    IF (x.mode # varMd) OR (x.obj = NIL) OR x.hasPtr OR (x.off # 0) THEN
      RETURN FALSE
    END;
    lim := forTop;
    IF lim > MaxForTrack THEN lim := MaxForTrack END;
    i := lim - 1;
    WHILE i >= 0 DO
      IF forObj[i] = x.obj THEN
        RETURN (forLo[i] >= min) & (forHi[i] <= max)
      END;
      DEC(i);
    END;
    RETURN FALSE
  END InForBound;

  PROCEDURE CheckRange(VAR x: Item; min, max: INTEGER);
    VAR v, cLo, cHi, bad: LONGINT;
        bt: StrPtr;
  BEGIN
    IF NOT rngchk THEN RETURN END;
    IF InForBound(x, LONG(min), LONG(max)) THEN RETURN END;
    EnsureOpenBlock;
    v := LoadI32(x);
    bt := BaseTyp(x.typ);
    IF bt^.form = LWord THEN
      IF max < 0 THEN
        EStr("    trap_if 1"); ELn;
      ELSE
        cHi := NewReg();
        EStr("    "); EReg(cHi); EStr(" = cmp_gt_u.i32 "); EReg(v); EStr(", "); EInt(max); ELn;
        IF min > 0 THEN
          cLo := NewReg();
          EStr("    "); EReg(cLo); EStr(" = cmp_lt_u.i32 "); EReg(v); EStr(", "); EInt(min); ELn;
          bad := NewReg();
          EStr("    "); EReg(bad); EStr(" = or.i8 "); EReg(cLo); EStr(", "); EReg(cHi); ELn;
          EStr("    trap_if "); EReg(bad); ELn;
        ELSE
          EStr("    trap_if "); EReg(cHi); ELn;
        END;
      END;
      RETURN
    END;
    EmitRangeTrap(v, min, max);
  END CheckRange;

  PROCEDURE CheckClimit(VAR x: Item; limit: LONGINT);
    VAR v, bad: LONGINT;
  BEGIN
    IF NOT rngchk THEN RETURN END;
    IF InForBound(x, 0D, limit) THEN RETURN END;
    EnsureOpenBlock;
    v := LoadI32(x);
    IF limit < 0D THEN
      EStr("    trap_if 1"); ELn;
    ELSE
      bad := NewReg();
      EStr("    "); EReg(bad); EStr(" = cmp_gt_u.i32 "); EReg(v); EStr(", "); ELong(limit); ELn;
      EStr("    trap_if "); EReg(bad); ELn;
    END;
  END CheckClimit;

  PROCEDURE CheckHigh(VAR x: Item; hiReg: LONGINT);
    VAR v, bad: LONGINT;
  BEGIN
    IF NOT rngchk THEN RETURN END;
    EnsureOpenBlock;
    v := LoadI32(x);
    bad := NewReg();
    EStr("    "); EReg(bad); EStr(" = cmp_gt_u.i32 "); EReg(v); EStr(", "); EReg(hiReg); ELn;
    EStr("    trap_if "); EReg(bad); ELn;
  END CheckHigh;

  PROCEDURE CheckPointer(VAR x: Item);
    VAR v, isNil: LONGINT;
  BEGIN
    IF NOT rngchk THEN RETURN END;
    EnsureOpenBlock;
    v := LoadVal(x);
    isNil := NewReg();
    EStr("    "); EReg(isNil); EStr(" = cmp_eq.ptr "); EReg(v); EStr(", null"); ELn;
    EStr("    trap_if "); EReg(isNil); ELn;
  END CheckPointer;

  PROCEDURE GenHalt(code: INTEGER);
  BEGIN
    EnsureOpenBlock;
    EnsureRtFunc("M2__M2RT__Halt", '(%code: i16 signext) : void, cc "c", noreturn, nounwind');
    EStr("    call @M2__M2RT__Halt("); EInt(code); EStr(")"); ELn;
    EStr("    unreachable"); ELn;
    blockTerm := TRUE;
  END GenHalt;

  PROCEDURE GenHaltVal(VAR x: Item);
    VAR r: LONGINT;
  BEGIN
    EnsureOpenBlock;
    EnsureRtFunc("M2__M2RT__Halt", '(%code: i16 signext) : void, cc "c", noreturn, nounwind');
    r := LoadVal(x);
    r := EmitCast(r, x.typ, inttyp);
    EStr("    call @M2__M2RT__Halt("); EReg(r); EStr(")"); ELn;
    EStr("    unreachable"); ELn;
    blockTerm := TRUE;
  END GenHaltVal;

  (* ---- Procedure Prologue, Calls, Control Flow ---- *)

  PROCEDURE EmitProcPrologue(procObj: ObjPtr; VAR frameAdr: INTEGER;
                             useIndiv: BOOLEAN);
    (* Copy incoming PIR parameters into their local slots (individual allocas or %fp) *)
    VAR p: ParPtr;
        obj: ObjPtr;
        idx, slotOff, al, hiAlign, esz: INTEGER;
        ty: ARRAY [0..15] OF CHAR;
        sp, hiP, cnt, bytes, copyP, one, ge1, safeB: LONGINT;
        indiv, isDyn: BOOLEAN;
  BEGIN
    SetEntryMode(TRUE);
    nDynParams := 0;
    IF NOT useIndiv THEN
      IF LONG(frameAdr) > curFrameSz THEN curFrameSz := LONG(frameAdr) END;
    END;

    (* Parameters were inserted as local Var objects in procObj^.firstLocal *)
    idx := 0;
    p := procObj^.firstParam;
    obj := procObj^.firstLocal;
    WHILE (p # NIL) & (obj # NIL) DO
      isDyn := (p^.typ^.form = Array) & p^.typ^.dyn;
      indiv := useIndiv & (nextReg < 32766D) &
               (isDyn OR p^.varpar OR
                ((p^.typ^.form # Array) & (p^.typ^.form # Record))) &
               ((NOT isDyn) OR (nDynParams < MaxDynParams));
      IF indiv THEN
        sp := NewReg();
        IF isDyn OR p^.varpar THEN
          EStr("    "); EReg(sp); EStr(" = alloca ptr, align ");
          EInt(TypeAlign(addrtyp)); ELn;
        ELSE
          PirTypeName(p^.typ, ty);
          EStr("    "); EReg(sp); EStr(" = alloca "); EStr(ty);
          EStr(", align "); EInt(TypeAlign(p^.typ)); ELn;
        END;
        obj^.vadr := -(SHORT(sp) + 1);
      ELSE
        IF LONG(frameAdr) > curFrameSz THEN curFrameSz := LONG(frameAdr) END;
        slotOff := obj^.vadr;
        sp := NewReg();
        EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, ");
        EInt(slotOff); EStr(" [inbounds]"); ELn;
      END;

      IF isDyn THEN
        (* Open array parameter: %p<idx>: ptr, %p<idx>_hi: i32 *)
        IF nDynParams < MaxDynParams THEN
          dynAdr[nDynParams] := obj^.vadr;
          dynIdx[nDynParams] := idx;
          INC(nDynParams);
        END;
        IF p^.varpar THEN
          EStr("    store.ptr %p"); EInt(idx); EStr(", "); EReg(sp);
          EStr(", align "); EInt(TypeAlign(addrtyp)); ELn;
        ELSE
          (* Value open array: allocate dynamic copy on stack & memcpy *)
          esz := p^.typ^.ElemTyp^.size;
          IF esz <= 0 THEN
            safeB := NewReg();
            EStr("    "); EReg(safeB); EStr(" = const.iptr 1"); ELn;
            copyP := NewReg();
            EStr("    "); EReg(copyP); EStr(" = alloca_dyn "); EReg(safeB);
            EStr(", align "); EInt(TargetAlign); ELn;
          ELSE
            cnt := NewReg();
            EStr("    "); EReg(cnt); EStr(" = add.i32 %p"); EInt(idx);
            EStr("_hi, 1"); ELn;
            bytes := NewReg();
            EStr("    "); EReg(bytes); EStr(" = mul.i32 "); EReg(cnt);
            EStr(", "); EInt(esz); ELn;
            ge1 := NewReg();
            EStr("    "); EReg(ge1); EStr(" = cmp_gt_s.i32 "); EReg(bytes); EStr(", 0"); ELn;
            one := NewReg();
            EStr("    "); EReg(one); EStr(" = select.i32 "); EReg(ge1);
            EStr(", "); EReg(bytes); EStr(", 1"); ELn;
            safeB := NewReg();
            EStr("    "); EReg(safeB); EStr(" = icvt_s.iptr "); EReg(one); ELn;
            copyP := NewReg();
            EStr("    "); EReg(copyP); EStr(" = alloca_dyn "); EReg(safeB);
            EStr(", align "); EInt(TargetAlign); ELn;
            EStr("    memcpy "); EReg(copyP); EStr(", %p"); EInt(idx);
            EStr(", "); EReg(safeB); EStr(", align 1"); ELn;
          END;
          EStr("    store.ptr "); EReg(copyP); EStr(", "); EReg(sp);
          EStr(", align "); EInt(TypeAlign(addrtyp)); ELn;
        END;
        IF NOT indiv THEN
          hiP := NewReg();
          EStr("    "); EReg(hiP); EStr(" = ptr_add.iptr "); EReg(sp);
          EStr(", "); EInt(PtrSize); EStr(" [inbounds]"); ELn;
          hiAlign := TypeAlign(addrtyp);
          IF hiAlign > 4 THEN hiAlign := 4 END;
          EStr("    store.i32 %p"); EInt(idx); EStr("_hi, "); EReg(hiP);
          EStr(", align "); EInt(hiAlign); ELn;
        END;
      ELSIF p^.varpar THEN
        EStr("    store.ptr %p"); EInt(idx); EStr(", "); EReg(sp);
        EStr(", align "); EInt(TypeAlign(addrtyp)); ELn;
      ELSIF (p^.typ^.form = Array) OR (p^.typ^.form = Record) THEN
        IF p^.typ^.size > 0 THEN
          bytes := NewReg();
          EStr("    "); EReg(bytes); EStr(" = const.iptr "); EInt(p^.typ^.size); ELn;
          EStr("    memcpy "); EReg(sp); EStr(", %p"); EInt(idx);
          EStr(", "); EReg(bytes); EStr(", align 1"); ELn;
        END;
      ELSE
        PirTypeName(p^.typ, ty);
        al := TypeAlign(p^.typ);
        EStr("    store."); EStr(ty); EStr(" %p"); EInt(idx);
        EStr(", "); EReg(sp); EStr(", align "); EInt(al); ELn;
      END;
      IF DebugEnabled() THEN
        EmitDbgVar(obj^.name, obj^.typ, idx + 1, sp);
      END;
      INC(idx);
      p := p^.next;
      obj := obj^.next;
    END;
    WHILE obj # NIL DO
      IF (obj^.class = Var) & (obj^.vlev = curLev) THEN
        IF useIndiv & (nextReg < 32766D) &
           (obj^.typ^.form # Array) & (obj^.typ^.form # Record) THEN
          sp := NewReg();
          PirTypeName(obj^.typ, ty);
          EStr("    "); EReg(sp); EStr(" = alloca "); EStr(ty);
          EStr(", align "); EInt(TypeAlign(obj^.typ)); ELn;
          obj^.vadr := -(SHORT(sp) + 1);
          IF DebugEnabled() & (obj^.name > 0) THEN
            EmitDbgVar(obj^.name, obj^.typ, 0, sp);
          END;
        ELSE
          IF LONG(frameAdr) > curFrameSz THEN curFrameSz := LONG(frameAdr) END;
          IF DebugEnabled() & (obj^.name > 0) THEN
            sp := NewReg();
            EStr("    "); EReg(sp); EStr(" = ptr_add.iptr %fp, ");
            EInt(obj^.vadr); EStr(" [inbounds]"); ELn;
            EmitDbgVar(obj^.name, obj^.typ, 0, sp);
          END;
        END;
      END;
      obj := obj^.next;
    END;
    SetEntryMode(FALSE);
  END EmitProcPrologue;

  PROCEDURE EmitStaticLink(calleeLev: INTEGER): LONGINT;
    VAR r, next: LONGINT;
        steps: INTEGER;
  BEGIN
    EnsureOpenBlock;
    IF calleeLev = curLev THEN
      (* Direct child: pass our own %fp *)
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = copy.ptr %fp"); ELn;
      RETURN r
    END;
    (* Sibling or outer nested proc: walk up curLev - calleeLev links *)
    steps := curLev - calleeLev;
    r := NewReg();
    EStr("    "); EReg(r); EStr(" = load.ptr %fp, align "); EInt(TypeAlign(addrtyp)); ELn;
    DEC(steps);
    WHILE steps > 0 DO
      next := NewReg();
      EStr("    "); EReg(next); EStr(" = load.ptr "); EReg(r);
      EStr(", align "); EInt(TypeAlign(addrtyp)); ELn;
      r := next;
      DEC(steps);
    END;
    RETURN r
  END EmitStaticLink;

  PROCEDURE EmitDirectCall(procObj: ObjPtr; slReg: LONGINT;
                           hasSL: BOOLEAN;
                           VAR argRegs: ARRAY OF LONGINT;
                           nArgs: INTEGER;
                           VAR res: Item);
    VAR mObj: ObjPtr;
        r: LONGINT;
        i: INTEGER;
        first: BOOLEAN;
  BEGIN
    EnsureOpenBlock;
    mObj := FindModByNo(procObj^.pmod);
    IF procObj^.pmod > 0 THEN
      EnsureExtFunc(mObj, procObj);
    END;
    IF (procObj^.typ # NIL) & (procObj^.typ # notyp) THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = call ");
    ELSE
      r := 0D;
      EStr("    call ");
    END;
    EProcSym(mObj, procObj);
    ECh("(");
    first := TRUE;
    IF hasSL THEN
      EReg(slReg);
      first := FALSE;
    END;
    FOR i := 0 TO nArgs - 1 DO
      IF NOT first THEN EStr(", ") END;
      first := FALSE;
      EReg(argRegs[i]);
    END;
    ECh(")"); ELn;
    ClearItem(res);
    res.typ := procObj^.typ;
    IF (procObj^.typ # NIL) & (procObj^.typ # notyp) THEN
      res.mode := regMd;
      res.reg := r;
    ELSE
      res.mode := regMd;
      res.reg := 0D;
    END;
  END EmitDirectCall;

  PROCEDURE EmitIndirectCall(fnReg: LONGINT; fnTyp: StrPtr;
                             VAR argRegs: ARRAY OF LONGINT;
                             nArgs: INTEGER;
                             VAR res: Item);
    VAR sigId, i: INTEGER;
        r: LONGINT;
  BEGIN
    EnsureOpenBlock;
    sigId := InternSig(fnTyp^.firstPar, fnTyp^.resTyp);
    IF (fnTyp^.resTyp # NIL) & (fnTyp^.resTyp # notyp) THEN
      r := NewReg();
      EStr("    "); EReg(r); EStr(" = call_indirect @__sig_");
    ELSE
      r := 0D;
      EStr("    call_indirect @__sig_");
    END;
    EInt(sigId); EStr(", "); EReg(fnReg); ECh("(");
    FOR i := 0 TO nArgs - 1 DO
      IF i > 0 THEN EStr(", ") END;
      EReg(argRegs[i]);
    END;
    ECh(")"); ELn;
    ClearItem(res);
    res.typ := fnTyp^.resTyp;
    res.mode := regMd;
    res.reg := r;
  END EmitIndirectCall;

  PROCEDURE EmitReturn(hasVal: BOOLEAN; VAR x: Item; resTyp: StrPtr);
    VAR v: LONGINT;
  BEGIN
    EnsureOpenBlock;
    IF hasVal & (resTyp # NIL) & (resTyp # notyp) THEN
      v := LoadVal(x);
      v := EmitCast(v, x.typ, resTyp);
      EStr("    ret "); EReg(v); ELn;
    ELSE
      EStr("    ret"); ELn;
    END;
    blockTerm := TRUE;
  END EmitReturn;

  PROCEDURE EmitCondJump(VAR x: Item; falseLbl: INTEGER);
    VAR c: LONGINT;
        trueLbl: INTEGER;
  BEGIN
    EnsureOpenBlock;
    c := LoadBool(x);
    trueLbl := NewLabel();
    EStr("    br "); EReg(c); EStr(", "); ELbl(trueLbl);
    EStr(", "); ELbl(falseLbl); ELn;
    blockTerm := TRUE;
    EmitLabelDef(trueLbl);
  END EmitCondJump;

  PROCEDURE EmitCondJumpBack(VAR x: Item; loopLbl: INTEGER);
    VAR c: LONGINT;
        exitLbl: INTEGER;
  BEGIN
    EnsureOpenBlock;
    c := LoadBool(x);
    exitLbl := NewLabel();
    EStr("    br "); EReg(c); EStr(", "); ELbl(exitLbl);
    EStr(", "); ELbl(loopLbl); ELn;
    blockTerm := TRUE;
    EmitLabelDef(exitLbl);
  END EmitCondJumpBack;

  PROCEDURE EmitJump(lbl: INTEGER);
  BEGIN
    IF NOT blockTerm THEN
      EStr("    jmp "); ELbl(lbl); ELn;
      blockTerm := TRUE;
    END;
  END EmitJump;

  PROCEDURE InitM2HM;
  BEGIN
    curLev := 0;
    forTop := 0;
    nDynParams := 0;
  END InitM2HM;

END M2HA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
