MODULE ORG; (* N.Wirth, 16.4.2016 / 17.9.2018  Oberon-07 code generator *)
            (* Refactored to emit PIR v1.0.0 HIR, 2026                   *)
  IMPORT SYSTEM, ORS, ORB, ORL;

  CONST
    Reg*  = 10;   (* SSA register in x.reg *)
    RegI* = 11;   (* Address in x.reg + x.a byte offset *)
    Cond* = 12;   (* Short-circuit boolean in flight *)

    MaxCalls = 16;
    MaxArgs  = 40;
    MaxCases* = 128;

  TYPE
    Item* = RECORD
      mode*: INTEGER;
      type*: ORB.Type;
      a*, b*, r*: LONGINT;
      reg*: LONGINT;
      rdo*: BOOLEAN;
      deref*: BOOLEAN;
      isHex*: BOOLEAN;
      strIdx*: INTEGER;
      obj*: ORB.Object;
      condSlot*: LONGINT;
      endLbl*: INTEGER
    END ;

    CaseRange* = RECORD
      lo*, hi*: LONGINT;
      lbl*: INTEGER
    END ;

    CallFrame = RECORD
      isIndirect: BOOLEAN;
      fnReg: LONGINT;
      procObj: ORB.Object;
      fnType: ORB.Type;
      args: ARRAY MaxArgs OF LONGINT;
      nArgs: INTEGER
    END ;

  VAR
    curLev*: INTEGER;
    tdCount: LONGINT;
    nestedCount: INTEGER;
    check*: BOOLEAN;
    inCode: BOOLEAN;
    callStack: ARRAY MaxCalls OF CallFrame;
    callTop: INTEGER;

  (* ---- Internal Helpers ---- *)

  PROCEDURE ClearItem(VAR x: Item);
  BEGIN
    x.mode := ORB.Const; x.type := ORB.intType;
    x.a := 0; x.b := 0; x.r := 0; x.reg := 0;
    x.rdo := FALSE; x.deref := FALSE; x.isHex := FALSE; x.strIdx := -1;
    x.obj := NIL; x.condSlot := -1; x.endLbl := 0
  END ClearItem;

  PROCEDURE IsByteInt(t: ORB.Type): BOOLEAN;
  BEGIN RETURN (t # NIL) & (t.form = ORB.Int) & (t.size = 1)
  END IsByteInt;

  PROCEDURE SetCurLev*(lev: INTEGER);
  BEGIN curLev := lev
  END SetCurLev;

  PROCEDURE SetConstMode*(on: BOOLEAN; VAR saved: BOOLEAN);
  BEGIN
    IF on THEN saved := inCode; inCode := FALSE
    ELSE inCode := saved
    END
  END SetConstMode;

  PROCEDURE EmitTrap*(trapno: LONGINT);
  BEGIN
    ORL.EnsureOpenBlock;
    ORL.EnsureRtFunc("OR__ORRT__Trap", "(%no: i32 signext, %pos: i32 signext) : void");
    ORL.EStr("    call @OR__ORRT__Trap(");
    ORL.ELong(trapno); ORL.EStr(", "); ORL.ELong(ORS.Pos());
    ORL.EStr(")"); ORL.ELn;
    ORL.EStr("    trap"); ORL.ELn;
    ORL.SetBlockTerm(TRUE)
  END EmitTrap;

  PROCEDURE EmitJump*(lbl: INTEGER);
  BEGIN
    IF ~ORL.blockTerm THEN
      ORL.EStr("    jmp "); ORL.ELbl(lbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE)
    END
  END EmitJump;

  PROCEDURE PlaceLabel*(lbl: INTEGER);
  BEGIN ORL.EmitLabelDef(lbl)
  END PlaceLabel;

  (* ---- Address & Value Emission ---- *)

  PROCEDURE EmitSlotAddr(VAR x: Item): LONGINT;
    VAR r, base: LONGINT;
  BEGIN
    ORL.EnsureOpenBlock;
    IF x.r > 0 THEN (* local variable or parameter slot *)
      IF x.a < 0 THEN
        r := -x.a - 1
      ELSE
        ORL.EnsureFrame;
        IF x.a = 0 THEN
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = copy.ptr %fp"); ORL.ELn
        ELSE
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = ptr_add.iptr %fp, ");
          ORL.ELong(x.a); ORL.EStr(" [inbounds]"); ORL.ELn
        END
      END
    ELSE
      IF x.r < 0 THEN ORL.EnsureExtGlobal(-x.r) END ;
      base := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(base); ORL.EStr(" = addr ");
      ORL.EModGlobalSym(-x.r); ORL.ELn;
      IF x.a # 0 THEN
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = ptr_add.iptr ");
        ORL.EReg(base); ORL.EStr(", "); ORL.ELong(x.a); ORL.EStr(" [inbounds]"); ORL.ELn
      ELSE
        r := base
      END
    END ;
    RETURN r
  END EmitSlotAddr;

  PROCEDURE EmitAddr*(VAR x: Item): LONGINT;
    VAR p, p2: LONGINT;
  BEGIN
    ORL.EnsureOpenBlock;
    IF (x.mode = ORB.Const) & (x.type.form = ORB.String) THEN
      p := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = addr @__str_");
      ORL.ELong(x.a); ORL.ELn
    ELSIF (x.mode = ORB.Const) & (x.type.form = ORB.Proc) & (x.obj # NIL) THEN
      p := ORL.NewReg();
      IF x.r < 0 THEN ORL.EnsureExtFunc(-x.r, x.obj) END ;
      ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = addr ");
      IF x.r < 0 THEN ORL.EProcSym(-x.r, x.obj.name, 0)
      ELSIF x.r > 0 THEN ORL.EProcSym(0, x.obj.name, x.a)
      ELSE ORL.EProcSym(0, x.obj.name, 0)
      END ;
      ORL.ELn
    ELSIF x.mode = ORB.Var THEN
      p := EmitSlotAddr(x)
    ELSIF x.mode = ORB.Par THEN
      p := EmitSlotAddr(x);
      p2 := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(p2); ORL.EStr(" = load.ptr ");
      ORL.EReg(p); ORL.EStr(", align "); ORL.ELong(ORB.PtrSize); ORL.ELn;
      p := p2;
      IF x.b # 0 THEN
        p2 := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(p2); ORL.EStr(" = ptr_add.iptr ");
        ORL.EReg(p); ORL.EStr(", "); ORL.ELong(x.b); ORL.EStr(" [inbounds]"); ORL.ELn;
        p := p2
      END
    ELSIF x.mode = RegI THEN
      p := x.reg;
      IF x.a # 0 THEN
        p2 := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(p2); ORL.EStr(" = ptr_add.iptr ");
        ORL.EReg(p); ORL.EStr(", "); ORL.ELong(x.a); ORL.EStr(" [inbounds]"); ORL.ELn;
        p := p2
      END
    ELSE
      ORS.Mark("address error");
      p := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = const.ptr null"); ORL.ELn
    END ;
    RETURN p
  END EmitAddr;

  PROCEDURE LoadVal*(VAR x: Item): LONGINT;
    VAR r, p, bits: LONGINT;
      ty: ARRAY 16 OF CHAR;
      al: LONGINT;
  BEGIN
    ORL.EnsureOpenBlock;
    IF x.mode = Reg THEN
      r := x.reg
    ELSIF x.mode = Cond THEN
      r := x.reg; x.mode := Reg
    ELSIF x.mode = ORB.Const THEN
      IF x.type.form = ORB.String THEN
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = addr @__str_");
        ORL.ELong(x.a); ORL.ELn
      ELSIF x.type.form = ORB.Proc THEN
        IF x.obj # NIL THEN
          IF x.r > 0 THEN ORS.Mark("local procedure cannot be assigned") END ;
          r := EmitAddr(x)
        ELSE
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = const.ptr null"); ORL.ELn
        END
      ELSIF x.type.form IN {ORB.Pointer, ORB.NilTyp} THEN
        r := ORL.NewReg();
        IF x.a = 0 THEN
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = const.ptr null"); ORL.ELn
        ELSE
          bits := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(bits); ORL.EStr(" = const.i32 ");
          ORL.ELong(x.a); ORL.ELn;
          p := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = icvt_u.iptr ");
          ORL.EReg(bits); ORL.ELn;
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = inttoptr.ptr ");
          ORL.EReg(p); ORL.ELn
        END
      ELSIF x.type.form = ORB.Real THEN
        bits := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(bits); ORL.EStr(" = const.i32 ");
        ORL.ELong(x.a); ORL.ELn;
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = bitcast.f32 ");
        ORL.EReg(bits); ORL.ELn
      ELSIF x.type.form = ORB.Addr THEN
        bits := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(bits); ORL.EStr(" = const.i32 ");
        ORL.ELong(x.a); ORL.ELn;
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = icvt_u.iptr ");
        ORL.EReg(bits); ORL.ELn
      ELSIF x.type.form IN {ORB.Bool, ORB.Char} THEN
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = const.i8 ");
        ORL.ELong(x.a MOD 256); ORL.ELn
      ELSE
        (* Int, Byte, Set -> always i32 in SSA *)
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = const.i32 ");
        ORL.ELong(x.a); ORL.ELn
      END ;
      x.mode := Reg; x.reg := r
    ELSE
      p := EmitAddr(x);
      IF IsByteInt(x.type) THEN
        bits := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(bits); ORL.EStr(" = load.i8 ");
        ORL.EReg(p); ORL.EStr(", align 1"); ORL.ELn;
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = zext.i32 ");
        ORL.EReg(bits); ORL.ELn
      ELSE
        ORL.PirTypeName(x.type, ty);
        al := ORB.TypeAlign(x.type);
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = load."); ORL.EStr(ty);
        ORL.EStr(" "); ORL.EReg(p); ORL.EStr(", align "); ORL.ELong(al); ORL.ELn
      END ;
      x.mode := Reg; x.reg := r
    END ;
    RETURN r
  END LoadVal;

  PROCEDURE LoadOpenLen(VAR x: Item): LONGINT;
    VAR p, r: LONGINT;
  BEGIN
    ORL.EnsureOpenBlock;
    IF x.type.len >= 0 THEN
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = const.i32 ");
      ORL.ELong(x.type.len); ORL.ELn
    ELSE
      p := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(ORB.AlignUp(x.a + ORB.PtrSize, 4)); ORL.EStr(" [inbounds]"); ORL.ELn;
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = load.i32 ");
      ORL.EReg(p); ORL.EStr(", align 4"); ORL.ELn
    END ;
    RETURN r
  END LoadOpenLen;

  PROCEDURE LoadTypTagAdr(T: ORB.Type): LONGINT;
    VAR r: LONGINT;
  BEGIN
    ORL.EnsureOpenBlock;
    IF T.mno > 0 THEN ORL.EnsureExtTD(T.mno, T.len) END ;
    r := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = addr ");
    ORL.ETDSym(T.mno, T.len); ORL.ELn;
    RETURN r
  END LoadTypTagAdr;

  PROCEDURE LoadRecTag(VAR x: Item): LONGINT;
    VAR p, r: LONGINT;
  BEGIN
    ORL.EnsureOpenBlock;
    IF x.mode = ORB.Par THEN
      p := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(x.a + ORB.PtrSize); ORL.EStr(" [inbounds]"); ORL.ELn
    ELSE
      (* Dereferenced pointer p^: heap header tag lives at p - PtrSize *)
      p := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = ptr_add.iptr ");
      ORL.EReg(x.reg); ORL.EStr(", "); ORL.ELong(-ORB.PtrSize); ORL.EStr(" [inbounds]"); ORL.ELn
    END ;
    r := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = load.ptr ");
    ORL.EReg(p); ORL.EStr(", align "); ORL.ELong(ORB.PtrSize); ORL.ELn;
    RETURN r
  END LoadRecTag;

  (* ---- Item Constructors ---- *)

  PROCEDURE MakeConstItem*(VAR x: Item; typ: ORB.Type; val: LONGINT);
  BEGIN ClearItem(x); x.mode := ORB.Const; x.type := typ; x.a := val
  END MakeConstItem;

  PROCEDURE MakeRealItem*(VAR x: Item; val: REAL);
  BEGIN ClearItem(x); x.mode := ORB.Const; x.type := ORB.realType;
    x.a := SYSTEM.VAL(LONGINT, val)
  END MakeRealItem;

  PROCEDURE MakeStringItem*(VAR x: Item; len: LONGINT);
  BEGIN ClearItem(x); x.mode := ORB.Const; x.type := ORB.strType;
    x.a := ORL.AllocString(ORS.str, len);
    x.b := len;
    x.isHex := ORS.isHexStr;
    x.strIdx := ORB.SaveStr(ORS.str, len);
    IF len > 0 THEN x.r := ORD(ORS.str[0]) ELSE x.r := 0 END
  END MakeStringItem;

  PROCEDURE MakeItem*(VAR x: Item; y: ORB.Object; curlev: LONGINT);
    VAR buf: ARRAY 256 OF CHAR;
      slen: INTEGER;
  BEGIN ClearItem(x);
    x.mode := y.class; x.type := y.type; x.a := y.val; x.rdo := y.rdo; x.obj := y;
    IF y.class = ORB.Par THEN
      x.b := 0; x.r := y.lev
    ELSIF (y.class = ORB.Const) & (y.type.form = ORB.String) THEN
      IF y.val < 0 THEN
        ORB.GetStr(y.exno, buf, slen);
        y.val := ORL.AllocString(buf, slen)
      END ;
      x.a := y.val; x.b := y.lev; x.strIdx := y.exno;
      x.isHex := (x.b = 0) OR (x.b = 2) OR ((y.exno >= 0) & (ORB.GetStrByte(y.exno, x.b - 1) # 0));
      IF (x.b > 0) & (y.exno >= 0) THEN x.r := ORB.GetStrByte(y.exno, 0) ELSE x.r := 0 END
    ELSE
      x.r := y.lev
    END ;
    IF (y.lev > 0) & (y.lev # curlev) & ~(y.class IN {ORB.Const, ORB.Typ}) THEN
      ORS.Mark("not accessible")
    END
  END MakeItem;

  (* ---- Selectors ---- *)

  PROCEDURE Field*(VAR x: Item; y: ORB.Object);
    VAR p: LONGINT;
  BEGIN
    IF x.mode = ORB.Var THEN
      IF x.r >= 0 THEN x.a := x.a + y.val
      ELSE p := EmitAddr(x); x.mode := RegI; x.reg := p; x.a := y.val
      END
    ELSIF x.mode = RegI THEN x.a := x.a + y.val
    ELSIF x.mode = ORB.Par THEN
      p := EmitAddr(x); x.mode := RegI; x.reg := p; x.a := y.val; x.b := 0
    END ;
    x.deref := FALSE; x.obj := NIL
  END Field;

  PROCEDURE Index*(VAR x, y: Item);
    VAR s, lim, idxR, lenR, oob1, oob2, oob, idxPtr, offR, baseP, resP: LONGINT;
      okLbl, badLbl: INTEGER;
  BEGIN s := x.type.base.size; lim := x.type.len;
    IF (y.mode = ORB.Const) & (lim >= 0) THEN
      IF (y.a < 0) OR (y.a >= lim) THEN ORS.Mark("bad index") END ;
      IF x.mode IN {ORB.Var, RegI} THEN x.a := y.a * s + x.a
      ELSIF x.mode = ORB.Par THEN
        baseP := EmitAddr(x); x.mode := RegI; x.reg := baseP; x.a := y.a * s; x.b := 0
      END
    ELSE
      idxR := LoadVal(y);
      IF check THEN
        lenR := LoadOpenLen(x);
        oob1 := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(oob1); ORL.EStr(" = cmp_lt_s.i32 ");
        ORL.EReg(idxR); ORL.EStr(", 0"); ORL.ELn;
        oob2 := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(oob2); ORL.EStr(" = cmp_ge_s.i32 ");
        ORL.EReg(idxR); ORL.EStr(", "); ORL.EReg(lenR); ORL.ELn;
        oob := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(oob); ORL.EStr(" = or.i8 ");
        ORL.EReg(oob1); ORL.EStr(", "); ORL.EReg(oob2); ORL.ELn;
        badLbl := ORL.NewLabel(); okLbl := ORL.NewLabel();
        ORL.EStr("    br "); ORL.EReg(oob); ORL.EStr(", ");
        ORL.ELbl(badLbl); ORL.EStr(", "); ORL.ELbl(okLbl); ORL.ELn;
        ORL.SetBlockTerm(TRUE);
        PlaceLabel(badLbl);
        EmitTrap(1);
        PlaceLabel(okLbl)
      END ;
      baseP := EmitAddr(x);
      idxPtr := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(idxPtr); ORL.EStr(" = icvt_s.iptr ");
      ORL.EReg(idxR); ORL.ELn;
      IF s # 1 THEN
        offR := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(offR); ORL.EStr(" = mul.iptr ");
        ORL.EReg(idxPtr); ORL.EStr(", "); ORL.ELong(s); ORL.ELn
      ELSE
        offR := idxPtr
      END ;
      resP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(resP); ORL.EStr(" = ptr_add.iptr ");
      ORL.EReg(baseP); ORL.EStr(", "); ORL.EReg(offR); ORL.EStr(" [inbounds]"); ORL.ELn;
      x.mode := RegI; x.reg := resP; x.a := 0; x.b := 0
    END ;
    x.deref := FALSE; x.obj := NIL
  END Index;

  PROCEDURE DeRef*(VAR x: Item);
    VAR r, isNil: LONGINT; badLbl, okLbl: INTEGER;
  BEGIN
    r := LoadVal(x);
    IF check THEN
      isNil := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(isNil); ORL.EStr(" = cmp_eq.ptr ");
      ORL.EReg(r); ORL.EStr(", null"); ORL.ELn;
      badLbl := ORL.NewLabel(); okLbl := ORL.NewLabel();
      ORL.EStr("    br "); ORL.EReg(isNil); ORL.EStr(", ");
      ORL.ELbl(badLbl); ORL.EStr(", "); ORL.ELbl(okLbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE);
      PlaceLabel(badLbl);
      EmitTrap(4);
      PlaceLabel(okLbl)
    END ;
    x.mode := RegI; x.reg := r; x.a := 0; x.b := 0; x.rdo := FALSE; x.deref := TRUE; x.obj := NIL
  END DeRef;

  PROCEDURE BuildTD*(T: ORB.Type; VAR dc: LONGINT);
  BEGIN
    IF T.nofpar >= 8 THEN ORS.Mark("ext level too large")
    ELSE
      INC(tdCount);
      T.len := tdCount;
      ORL.EmitTD(T)
    END
  END BuildTD;

  PROCEDURE TypeTest*(VAR x: Item; T: ORB.Type; varpar, isguard: BOOLEAN);
    VAR ptrR, tagP, tdR, slotP, ancR, wantR, eqR, isNil, resSlot, resR: LONGINT;
      nonNilLbl, doneLbl, okLbl, badLbl: INTEGER;
      tmp: Item;
  BEGIN
    ORL.EnsureOpenBlock;
    IF isguard & ~check THEN
      x.obj := NIL
    ELSIF varpar THEN
      tdR := LoadRecTag(x);
      slotP := ORL.NewReg();
      IF T.nofpar > 0 THEN
        ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = ptr_add.iptr ");
        ORL.EReg(tdR); ORL.EStr(", "); ORL.ELong(T.nofpar * ORB.PtrSize); ORL.EStr(" [inbounds]"); ORL.ELn
      ELSE
        ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = copy.ptr "); ORL.EReg(tdR); ORL.ELn
      END ;
      ancR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(ancR); ORL.EStr(" = load.ptr ");
      ORL.EReg(slotP); ORL.EStr(", align "); ORL.ELong(ORB.PtrSize); ORL.ELn;
      wantR := LoadTypTagAdr(T);
      eqR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(eqR); ORL.EStr(" = cmp_eq.ptr ");
      ORL.EReg(ancR); ORL.EStr(", "); ORL.EReg(wantR); ORL.ELn;
      IF isguard THEN
        okLbl := ORL.NewLabel(); badLbl := ORL.NewLabel();
        ORL.EStr("    br "); ORL.EReg(eqR); ORL.EStr(", ");
        ORL.ELbl(okLbl); ORL.EStr(", "); ORL.ELbl(badLbl); ORL.ELn;
        ORL.SetBlockTerm(TRUE);
        PlaceLabel(badLbl); EmitTrap(2);
        PlaceLabel(okLbl);
        x.obj := NIL
      ELSE
        x.mode := Reg; x.reg := eqR; x.deref := FALSE; x.obj := NIL
      END
    ELSE
      (* Pointer type test / guard *)
      tmp := x;
      ptrR := LoadVal(tmp);
      resSlot := ORL.AllocFrame(1, 1);
      resR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(resR); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(resSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      IF isguard THEN
        (* NIL belongs to every pointer type for type guards in Project Oberon *)
        ORL.EStr("    store.i8 1, "); ORL.EReg(resR); ORL.EStr(", align 1"); ORL.ELn
      ELSE
        (* NIL IS T and CASE NIL OF ... evaluate to FALSE *)
        ORL.EStr("    store.i8 0, "); ORL.EReg(resR); ORL.EStr(", align 1"); ORL.ELn
      END ;
      isNil := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(isNil); ORL.EStr(" = cmp_eq.ptr ");
      ORL.EReg(ptrR); ORL.EStr(", null"); ORL.ELn;
      nonNilLbl := ORL.NewLabel(); doneLbl := ORL.NewLabel();
      ORL.EStr("    br "); ORL.EReg(isNil); ORL.EStr(", ");
      ORL.ELbl(doneLbl); ORL.EStr(", "); ORL.ELbl(nonNilLbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE);
      PlaceLabel(nonNilLbl);
      tagP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(tagP); ORL.EStr(" = ptr_add.iptr ");
      ORL.EReg(ptrR); ORL.EStr(", "); ORL.ELong(-ORB.PtrSize); ORL.EStr(" [inbounds]"); ORL.ELn;
      tdR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(tdR); ORL.EStr(" = load.ptr ");
      ORL.EReg(tagP); ORL.EStr(", align "); ORL.ELong(ORB.PtrSize); ORL.ELn;
      slotP := ORL.NewReg();
      IF T.nofpar > 0 THEN
        ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = ptr_add.iptr ");
        ORL.EReg(tdR); ORL.EStr(", "); ORL.ELong(T.nofpar * ORB.PtrSize); ORL.EStr(" [inbounds]"); ORL.ELn
      ELSE
        ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = copy.ptr "); ORL.EReg(tdR); ORL.ELn
      END ;
      ancR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(ancR); ORL.EStr(" = load.ptr ");
      ORL.EReg(slotP); ORL.EStr(", align "); ORL.ELong(ORB.PtrSize); ORL.ELn;
      wantR := LoadTypTagAdr(T);
      eqR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(eqR); ORL.EStr(" = cmp_eq.ptr ");
      ORL.EReg(ancR); ORL.EStr(", "); ORL.EReg(wantR); ORL.ELn;
      ORL.EStr("    store.i8 "); ORL.EReg(eqR); ORL.EStr(", ");
      ORL.EReg(resR); ORL.EStr(", align 1"); ORL.ELn;
      PlaceLabel(doneLbl);
      eqR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(eqR); ORL.EStr(" = load.i8 ");
      ORL.EReg(resR); ORL.EStr(", align 1"); ORL.ELn;
      IF isguard THEN
        okLbl := ORL.NewLabel(); badLbl := ORL.NewLabel();
        ORL.EStr("    br "); ORL.EReg(eqR); ORL.EStr(", ");
        ORL.ELbl(okLbl); ORL.EStr(", "); ORL.ELbl(badLbl); ORL.ELn;
        ORL.SetBlockTerm(TRUE);
        PlaceLabel(badLbl); EmitTrap(2);
        PlaceLabel(okLbl);
        x.obj := NIL
      ELSE
        x.mode := Reg; x.reg := eqR; x.deref := FALSE; x.obj := NIL
      END
    END
  END TypeTest;

  (* ---- Boolean Operators (Short-Circuit) ---- *)

  PROCEDURE Not*(VAR x: Item);
    VAR v, r: LONGINT;
  BEGIN
    IF x.mode = ORB.Const THEN
      IF x.a = 0 THEN x.a := 1 ELSE x.a := 0 END
    ELSE
      v := LoadVal(x);
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = xor.i8 ");
      ORL.EReg(v); ORL.EStr(", 1"); ORL.ELn;
      x.mode := Reg; x.reg := r
    END
  END Not;

  PROCEDURE And1*(VAR x: Item);
    VAR v, slotP: LONGINT; rhsLbl: INTEGER;
  BEGIN
    IF ~inCode & (x.mode = ORB.Const) THEN
      (* Constant expression outside code: defer to And2 *)
    ELSIF x.mode # ORB.Const THEN
      v := LoadVal(x);
      x.condSlot := ORL.AllocFrame(1, 1);
      x.endLbl := ORL.NewLabel();
      rhsLbl := ORL.NewLabel();
      slotP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(x.condSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      ORL.EStr("    store.i8 0, "); ORL.EReg(slotP); ORL.EStr(", align 1"); ORL.ELn;
      ORL.EStr("    br "); ORL.EReg(v); ORL.EStr(", ");
      ORL.ELbl(rhsLbl); ORL.EStr(", "); ORL.ELbl(x.endLbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE);
      PlaceLabel(rhsLbl);
      x.mode := Cond
    ELSIF x.a = 0 THEN
      ORL.EnsureOpenBlock;
      x.condSlot := ORL.AllocFrame(1, 1);
      x.endLbl := ORL.NewLabel();
      rhsLbl := ORL.NewLabel();
      slotP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(x.condSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      ORL.EStr("    store.i8 0, "); ORL.EReg(slotP); ORL.EStr(", align 1"); ORL.ELn;
      EmitJump(x.endLbl);
      PlaceLabel(rhsLbl);
      x.mode := Cond
    END
  END And1;

  PROCEDURE And2*(VAR x, y: Item);
    VAR v, slotP, r: LONGINT;
  BEGIN
    IF x.mode = Cond THEN
      v := LoadVal(y);
      slotP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(x.condSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      ORL.EStr("    store.i8 "); ORL.EReg(v); ORL.EStr(", ");
      ORL.EReg(slotP); ORL.EStr(", align 1"); ORL.ELn;
      PlaceLabel(x.endLbl);
      slotP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(x.condSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = load.i8 ");
      ORL.EReg(slotP); ORL.EStr(", align 1"); ORL.ELn;
      x.mode := Reg; x.reg := r; x.type := ORB.boolType
    ELSIF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      IF (x.a # 0) & (y.a # 0) THEN x.a := 1 ELSE x.a := 0 END
    ELSE
      x := y
    END
  END And2;

  PROCEDURE Or1*(VAR x: Item);
    VAR v, slotP: LONGINT; rhsLbl: INTEGER;
  BEGIN
    IF ~inCode & (x.mode = ORB.Const) THEN
      (* Constant expression outside code: defer to Or2 *)
    ELSIF x.mode # ORB.Const THEN
      v := LoadVal(x);
      x.condSlot := ORL.AllocFrame(1, 1);
      x.endLbl := ORL.NewLabel();
      rhsLbl := ORL.NewLabel();
      slotP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(x.condSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      ORL.EStr("    store.i8 1, "); ORL.EReg(slotP); ORL.EStr(", align 1"); ORL.ELn;
      ORL.EStr("    br "); ORL.EReg(v); ORL.EStr(", ");
      ORL.ELbl(x.endLbl); ORL.EStr(", "); ORL.ELbl(rhsLbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE);
      PlaceLabel(rhsLbl);
      x.mode := Cond
    ELSIF x.a # 0 THEN
      ORL.EnsureOpenBlock;
      x.condSlot := ORL.AllocFrame(1, 1);
      x.endLbl := ORL.NewLabel();
      rhsLbl := ORL.NewLabel();
      slotP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(x.condSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      ORL.EStr("    store.i8 1, "); ORL.EReg(slotP); ORL.EStr(", align 1"); ORL.ELn;
      EmitJump(x.endLbl);
      PlaceLabel(rhsLbl);
      x.mode := Cond
    END
  END Or1;

  PROCEDURE Or2*(VAR x, y: Item);
    VAR v, slotP, r: LONGINT;
  BEGIN
    IF x.mode = Cond THEN
      v := LoadVal(y);
      slotP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(x.condSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      ORL.EStr("    store.i8 "); ORL.EReg(v); ORL.EStr(", ");
      ORL.EReg(slotP); ORL.EStr(", align 1"); ORL.ELn;
      PlaceLabel(x.endLbl);
      slotP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(slotP); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(x.condSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = load.i8 ");
      ORL.EReg(slotP); ORL.EStr(", align 1"); ORL.ELn;
      x.mode := Reg; x.reg := r; x.type := ORB.boolType
    ELSIF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      IF (x.a # 0) OR (y.a # 0) THEN x.a := 1 ELSE x.a := 0 END
    ELSE
      x := y
    END
  END Or2;

  (* ---- Arithmetic, Real, and Set Operators ---- *)

  PROCEDURE Neg*(VAR x: Item);
    VAR v, r: LONGINT;
  BEGIN
    IF x.type.form = ORB.Int THEN
      IF x.mode = ORB.Const THEN x.a := -x.a
      ELSE
        v := LoadVal(x); r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = neg.i32 "); ORL.EReg(v); ORL.ELn;
        x.mode := Reg; x.reg := r
      END ;
      x.type := ORB.intType
    ELSIF x.type.form = ORB.Real THEN
      IF x.mode = ORB.Const THEN x.a := SYSTEM.VAL(LONGINT, -SYSTEM.VAL(REAL, x.a))
      ELSE
        v := LoadVal(x); r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = fneg.f32 "); ORL.EReg(v); ORL.ELn;
        x.mode := Reg; x.reg := r
      END
    ELSE (* Set complement *)
      IF x.mode = ORB.Const THEN x.a := -x.a - 1
      ELSE
        v := LoadVal(x); r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = xor.i32 "); ORL.EReg(v); ORL.EStr(", -1"); ORL.ELn;
        x.mode := Reg; x.reg := r
      END
    END
  END Neg;

  PROCEDURE AddOp*(op: LONGINT; VAR x, y: Item);
    VAR vx, vy, r: LONGINT;
  BEGIN
    IF (x.type.form IN {ORB.Addr, ORB.Pointer}) OR (y.type.form IN {ORB.Addr, ORB.Pointer}) THEN
      vx := LoadVal(x);
      IF x.type.form = ORB.Pointer THEN
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = ptrtoint.iptr "); ORL.EReg(vx); ORL.ELn;
        vx := r
      ELSIF x.type.form # ORB.Addr THEN
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = icvt_s.iptr "); ORL.EReg(vx); ORL.ELn;
        vx := r
      END ;
      vy := LoadVal(y);
      IF y.type.form = ORB.Pointer THEN
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = ptrtoint.iptr "); ORL.EReg(vy); ORL.ELn;
        vy := r
      ELSIF y.type.form # ORB.Addr THEN
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = icvt_s.iptr "); ORL.EReg(vy); ORL.ELn;
        vy := r
      END ;
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r);
      IF op = ORS.plus THEN ORL.EStr(" = add.iptr ") ELSE ORL.EStr(" = sub.iptr ") END ;
      ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy); ORL.ELn;
      x.mode := Reg; x.reg := r; x.type := ORB.addrType
    ELSIF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      IF op = ORS.plus THEN x.a := x.a + y.a ELSE x.a := x.a - y.a END ;
      x.type := ORB.intType
    ELSE
      vx := LoadVal(x); vy := LoadVal(y); r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r);
      IF op = ORS.plus THEN ORL.EStr(" = add.i32 ") ELSE ORL.EStr(" = sub.i32 ") END ;
      ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy); ORL.ELn;
      x.mode := Reg; x.reg := r; x.type := ORB.intType
    END
  END AddOp;

  PROCEDURE MulOp*(VAR x, y: Item);
    VAR vx, vy, r: LONGINT;
  BEGIN
    IF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      x.a := x.a * y.a; x.type := ORB.intType
    ELSE
      vx := LoadVal(x); vy := LoadVal(y); r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = mul.i32 ");
      ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy); ORL.ELn;
      x.mode := Reg; x.reg := r; x.type := ORB.intType
    END
  END MulOp;

  PROCEDURE Log2(n: LONGINT): LONGINT;
    VAR k, p: LONGINT;
  BEGIN
    k := 0; p := 1;
    WHILE (p < n) & (k < 30) DO p := p * 2; INC(k) END ;
    IF p # n THEN k := -1 END ;
    RETURN k
  END Log2;

  PROCEDURE DivOp*(op: LONGINT; VAR x, y: Item);
    VAR vx, vy, q0, r0, negR, adj, res, bad, k: LONGINT;
      badLbl, okLbl: INTEGER;
      yConst, useUnsafe: BOOLEAN;
  BEGIN
    (* Oberon-07 DIV and MOD use Euclidean / floor division (divisor > 0) *)
    IF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      IF y.a > 0 THEN
        IF op = ORS.div THEN x.a := x.a DIV y.a ELSE x.a := x.a MOD y.a END
      ELSE ORS.Mark("bad divisor")
      END ;
      x.type := ORB.intType
    ELSIF (y.mode = ORB.Const) & (y.a <= 0) THEN
      ORS.Mark("bad divisor");
      x.mode := ORB.Const; x.a := 0; x.type := ORB.intType
    ELSE
      yConst := y.mode = ORB.Const;
      IF yConst THEN k := Log2(y.a) ELSE k := -1 END ;
      IF k >= 0 THEN
        vx := LoadVal(x);
        IF op = ORS.div THEN
          IF k = 0 THEN
            res := vx
          ELSE
            res := ORL.NewReg();
            ORL.EStr("    "); ORL.EReg(res); ORL.EStr(" = sar.i32 ");
            ORL.EReg(vx); ORL.EStr(", "); ORL.ELong(k); ORL.ELn
          END
        ELSE
          res := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(res); ORL.EStr(" = and.i32 ");
          ORL.EReg(vx); ORL.EStr(", "); ORL.ELong(y.a - 1); ORL.ELn
        END ;
        x.mode := Reg; x.reg := res; x.type := ORB.intType
      ELSE
        vx := LoadVal(x); vy := LoadVal(y);
        IF check & ~yConst THEN
          bad := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(bad); ORL.EStr(" = cmp_le_s.i32 ");
          ORL.EReg(vy); ORL.EStr(", 0"); ORL.ELn;
          badLbl := ORL.NewLabel(); okLbl := ORL.NewLabel();
          ORL.EStr("    br "); ORL.EReg(bad); ORL.EStr(", ");
          ORL.ELbl(badLbl); ORL.EStr(", "); ORL.ELbl(okLbl); ORL.ELn;
          ORL.SetBlockTerm(TRUE);
          PlaceLabel(badLbl); EmitTrap(8);
          PlaceLabel(okLbl)
        END ;
        useUnsafe := yConst OR check;
        r0 := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r0); ORL.EStr(" = rem_s.i32 ");
        ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy);
        IF useUnsafe THEN ORL.EStr(" [unsafe]") END ;
        ORL.ELn;
        negR := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(negR); ORL.EStr(" = cmp_lt_s.i32 ");
        ORL.EReg(r0); ORL.EStr(", 0"); ORL.ELn;
        IF op = ORS.div THEN
          q0 := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(q0); ORL.EStr(" = div_s.i32 ");
          ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy);
          IF useUnsafe THEN ORL.EStr(" [unsafe]") END ;
          ORL.ELn;
          adj := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(adj); ORL.EStr(" = sub.i32 ");
          ORL.EReg(q0); ORL.EStr(", 1"); ORL.ELn;
          res := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(res); ORL.EStr(" = select.i32 ");
          ORL.EReg(negR); ORL.EStr(", "); ORL.EReg(adj); ORL.EStr(", "); ORL.EReg(q0); ORL.ELn
        ELSE
          adj := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(adj); ORL.EStr(" = add.i32 ");
          ORL.EReg(r0); ORL.EStr(", "); ORL.EReg(vy); ORL.ELn;
          res := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(res); ORL.EStr(" = select.i32 ");
          ORL.EReg(negR); ORL.EStr(", "); ORL.EReg(adj); ORL.EStr(", "); ORL.EReg(r0); ORL.ELn
        END ;
        x.mode := Reg; x.reg := res; x.type := ORB.intType
      END
    END
  END DivOp;

  PROCEDURE RealOp*(op: INTEGER; VAR x, y: Item);
    VAR vx, vy, r: LONGINT;
      rx, ry, rr: REAL;
  BEGIN
    IF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      rx := SYSTEM.VAL(REAL, x.a); ry := SYSTEM.VAL(REAL, y.a);
      IF op = ORS.plus THEN rr := rx + ry
      ELSIF op = ORS.minus THEN rr := rx - ry
      ELSIF op = ORS.times THEN rr := rx * ry
      ELSE rr := rx / ry
      END ;
      x.a := SYSTEM.VAL(LONGINT, rr)
    ELSE
      vx := LoadVal(x); vy := LoadVal(y); r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r);
      IF op = ORS.plus THEN ORL.EStr(" = fadd.f32 ")
      ELSIF op = ORS.minus THEN ORL.EStr(" = fsub.f32 ")
      ELSIF op = ORS.times THEN ORL.EStr(" = fmul.f32 ")
      ELSE ORL.EStr(" = fdiv.f32 ")
      END ;
      ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy); ORL.ELn;
      x.mode := Reg; x.reg := r
    END
  END RealOp;

  PROCEDURE Singleton*(VAR x: Item);
    VAR v, ok, vm, sh, r: LONGINT;
  BEGIN
    IF x.mode = ORB.Const THEN
      IF (x.a >= 0) & (x.a < 32) THEN x.a := LSL(1, x.a) ELSE x.a := 0 END
    ELSE
      v := LoadVal(x);
      ok := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(ok); ORL.EStr(" = cmp_lt_u.i32 "); ORL.EReg(v); ORL.EStr(", 32"); ORL.ELn;
      vm := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(vm); ORL.EStr(" = and.i32 "); ORL.EReg(v); ORL.EStr(", 31"); ORL.ELn;
      sh := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(sh); ORL.EStr(" = shl.i32 1, "); ORL.EReg(vm); ORL.ELn;
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = select.i32 ");
      ORL.EReg(ok); ORL.EStr(", "); ORL.EReg(sh); ORL.EStr(", 0"); ORL.ELn;
      x.mode := Reg; x.reg := r
    END ;
    x.type := ORB.setType
  END Singleton;

  PROCEDURE Set*(VAR x, y: Item);
    VAR vx, vy, vxm, sh, shm, m1, m2, band, le, okx, oky, ok1, ok, res: LONGINT;
      s: SET;
  BEGIN
    IF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      IF (x.a <= y.a) & (x.a >= 0) & (y.a < 32) THEN
        s := {x.a .. y.a};
        x.a := SYSTEM.VAL(LONGINT, s)
      ELSE x.a := 0
      END
    ELSE
      vx := LoadVal(x); vy := LoadVal(y);
      le := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(le); ORL.EStr(" = cmp_le_s.i32 ");
      ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy); ORL.ELn;
      okx := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(okx); ORL.EStr(" = cmp_lt_u.i32 "); ORL.EReg(vx); ORL.EStr(", 32"); ORL.ELn;
      oky := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(oky); ORL.EStr(" = cmp_lt_u.i32 "); ORL.EReg(vy); ORL.EStr(", 32"); ORL.ELn;
      ok1 := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(ok1); ORL.EStr(" = and.i8 "); ORL.EReg(okx); ORL.EStr(", "); ORL.EReg(oky); ORL.ELn;
      ok := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(ok); ORL.EStr(" = and.i8 "); ORL.EReg(ok1); ORL.EStr(", "); ORL.EReg(le); ORL.ELn;
      vxm := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(vxm); ORL.EStr(" = and.i32 "); ORL.EReg(vx); ORL.EStr(", 31"); ORL.ELn;
      m1 := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(m1); ORL.EStr(" = shl.i32 -1, "); ORL.EReg(vxm); ORL.ELn;
      sh := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(sh); ORL.EStr(" = sub.i32 31, "); ORL.EReg(vy); ORL.ELn;
      shm := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(shm); ORL.EStr(" = and.i32 "); ORL.EReg(sh); ORL.EStr(", 31"); ORL.ELn;
      m2 := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(m2); ORL.EStr(" = shr.i32 -1, "); ORL.EReg(shm); ORL.ELn;
      band := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(band); ORL.EStr(" = and.i32 ");
      ORL.EReg(m1); ORL.EStr(", "); ORL.EReg(m2); ORL.ELn;
      res := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(res); ORL.EStr(" = select.i32 ");
      ORL.EReg(ok); ORL.EStr(", "); ORL.EReg(band); ORL.EStr(", 0"); ORL.ELn;
      x.mode := Reg; x.reg := res
    END ;
    x.type := ORB.setType
  END Set;

  PROCEDURE In*(VAR x, y: Item);
    VAR vx, vy, inr, vxm, sh, bit, nz, res: LONGINT;
  BEGIN
    IF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      IF (x.a >= 0) & (x.a < 32) & (x.a IN SYSTEM.VAL(SET, y.a)) THEN x.a := 1 ELSE x.a := 0 END
    ELSE
      vx := LoadVal(x); vy := LoadVal(y);
      inr := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(inr); ORL.EStr(" = cmp_lt_u.i32 "); ORL.EReg(vx); ORL.EStr(", 32"); ORL.ELn;
      vxm := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(vxm); ORL.EStr(" = and.i32 "); ORL.EReg(vx); ORL.EStr(", 31"); ORL.ELn;
      sh := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(sh); ORL.EStr(" = shr.i32 "); ORL.EReg(vy); ORL.EStr(", "); ORL.EReg(vxm); ORL.ELn;
      bit := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(bit); ORL.EStr(" = and.i32 "); ORL.EReg(sh); ORL.EStr(", 1"); ORL.ELn;
      nz := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(nz); ORL.EStr(" = cmp_ne.i32 "); ORL.EReg(bit); ORL.EStr(", 0"); ORL.ELn;
      res := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(res); ORL.EStr(" = and.i8 "); ORL.EReg(inr); ORL.EStr(", "); ORL.EReg(nz); ORL.ELn;
      x.mode := Reg; x.reg := res
    END ;
    x.type := ORB.boolType
  END In;

  PROCEDURE SetOp*(op: LONGINT; VAR x, y: Item);
    VAR vx, vy, ny, r: LONGINT;
      xset, yset: SET;
  BEGIN
    IF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      xset := SYSTEM.VAL(SET, x.a); yset := SYSTEM.VAL(SET, y.a);
      IF op = ORS.plus THEN xset := xset + yset
      ELSIF op = ORS.minus THEN xset := xset - yset
      ELSIF op = ORS.times THEN xset := xset * yset
      ELSIF op = ORS.rdiv THEN xset := xset / yset
      END ;
      x.a := SYSTEM.VAL(LONGINT, xset)
    ELSE
      vx := LoadVal(x); vy := LoadVal(y);
      IF op = ORS.minus THEN
        ny := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(ny); ORL.EStr(" = xor.i32 "); ORL.EReg(vy); ORL.EStr(", -1"); ORL.ELn;
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = and.i32 "); ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(ny); ORL.ELn
      ELSE
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r);
        IF op = ORS.plus THEN ORL.EStr(" = or.i32 ")
        ELSIF op = ORS.times THEN ORL.EStr(" = and.i32 ")
        ELSE ORL.EStr(" = xor.i32 ")
        END ;
        ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy); ORL.ELn
      END ;
      x.mode := Reg; x.reg := r
    END ;
    x.type := ORB.setType
  END SetOp;

  (* ---- Relations ---- *)

  PROCEDURE EmitCmpOp(op: INTEGER; ty: ARRAY OF CHAR; isSigned: BOOLEAN);
  BEGIN
    IF op = ORS.eql THEN ORL.EStr("cmp_eq.")
    ELSIF op = ORS.neq THEN ORL.EStr("cmp_ne.")
    ELSIF op = ORS.lss THEN
      IF isSigned THEN ORL.EStr("cmp_lt_s.") ELSE ORL.EStr("cmp_lt_u.") END
    ELSIF op = ORS.leq THEN
      IF isSigned THEN ORL.EStr("cmp_le_s.") ELSE ORL.EStr("cmp_le_u.") END
    ELSIF op = ORS.gtr THEN
      IF isSigned THEN ORL.EStr("cmp_gt_s.") ELSE ORL.EStr("cmp_gt_u.") END
    ELSE
      IF isSigned THEN ORL.EStr("cmp_ge_s.") ELSE ORL.EStr("cmp_ge_u.") END
    END ;
    ORL.EStr(ty)
  END EmitCmpOp;

  PROCEDURE IntRelation*(op: INTEGER; VAR x, y: Item);
    VAR vx, vy, r: LONGINT;
      ty: ARRAY 16 OF CHAR;
      isSigned, c: BOOLEAN;
  BEGIN
    IF (x.mode = ORB.Const) & (y.mode = ORB.Const) &
       (x.type.form IN {ORB.Int, ORB.Char, ORB.Bool, ORB.Set, ORB.NilTyp, ORB.Addr}) &
       (y.type.form IN {ORB.Int, ORB.Char, ORB.Bool, ORB.Set, ORB.NilTyp, ORB.Addr}) THEN
      IF op = ORS.eql THEN c := x.a = y.a
      ELSIF op = ORS.neq THEN c := x.a # y.a
      ELSIF op = ORS.lss THEN c := x.a < y.a
      ELSIF op = ORS.leq THEN c := x.a <= y.a
      ELSIF op = ORS.gtr THEN c := x.a > y.a
      ELSE c := x.a >= y.a
      END ;
      IF c THEN x.a := 1 ELSE x.a := 0 END ;
      x.type := ORB.boolType
    ELSE
      vx := LoadVal(x); vy := LoadVal(y);
      IF x.type.form IN {ORB.Pointer, ORB.Proc, ORB.NilTyp} THEN
        ORL.PirTypeName(ORB.nilType, ty); isSigned := FALSE
      ELSIF x.type.form = ORB.Addr THEN
        ORL.PirTypeName(ORB.addrType, ty); isSigned := FALSE
      ELSIF x.type.form IN {ORB.Char, ORB.Bool} THEN
        ORL.PirTypeName(ORB.charType, ty); isSigned := FALSE
      ELSIF x.type.form = ORB.Set THEN
        ORL.PirTypeName(ORB.setType, ty); isSigned := FALSE
      ELSE
        ORL.PirTypeName(ORB.intType, ty); isSigned := TRUE
      END ;
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = ");
      EmitCmpOp(op, ty, isSigned);
      ORL.EStr(" "); ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy); ORL.ELn;
      x.mode := Reg; x.reg := r; x.type := ORB.boolType
    END
  END IntRelation;

  PROCEDURE RealRelation*(op: INTEGER; VAR x, y: Item);
    VAR vx, vy, r: LONGINT;
      rx, ry: REAL;
      c: BOOLEAN;
  BEGIN
    IF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      rx := SYSTEM.VAL(REAL, x.a); ry := SYSTEM.VAL(REAL, y.a);
      IF op = ORS.eql THEN c := rx = ry
      ELSIF op = ORS.neq THEN c := rx # ry
      ELSIF op = ORS.lss THEN c := rx < ry
      ELSIF op = ORS.leq THEN c := rx <= ry
      ELSIF op = ORS.gtr THEN c := rx > ry
      ELSE c := rx >= ry
      END ;
      IF c THEN x.a := 1 ELSE x.a := 0 END ;
      x.type := ORB.boolType
    ELSE
      vx := LoadVal(x); vy := LoadVal(y);
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = ");
      IF op = ORS.eql THEN ORL.EStr("fcmp_oeq.f32 ")
      ELSIF op = ORS.neq THEN ORL.EStr("fcmp_une.f32 ")
      ELSIF op = ORS.lss THEN ORL.EStr("fcmp_olt.f32 ")
      ELSIF op = ORS.leq THEN ORL.EStr("fcmp_ole.f32 ")
      ELSIF op = ORS.gtr THEN ORL.EStr("fcmp_ogt.f32 ")
      ELSE ORL.EStr("fcmp_oge.f32 ")
      END ;
      ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy); ORL.ELn;
      x.mode := Reg; x.reg := r; x.type := ORB.boolType
    END
  END RealRelation;

  PROCEDURE EmitStrChar(baseP, iR, iPtr, bound, slot: LONGINT): LONGINT;
    VAR cP, addr, chR, inB: LONGINT;
      ldLbl, zrLbl, afLbl: INTEGER;
  BEGIN
    cP := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(cP); ORL.EStr(" = ptr_add.iptr %fp, "); ORL.ELong(slot); ORL.EStr(" [inbounds]"); ORL.ELn;
    IF bound >= 0 THEN
      inB := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(inB); ORL.EStr(" = cmp_lt_s.i32 "); ORL.EReg(iR);
      ORL.EStr(", "); ORL.ELong(bound); ORL.ELn;
      ldLbl := ORL.NewLabel(); zrLbl := ORL.NewLabel(); afLbl := ORL.NewLabel();
      ORL.EStr("    br "); ORL.EReg(inB); ORL.EStr(", ");
      ORL.ELbl(ldLbl); ORL.EStr(", "); ORL.ELbl(zrLbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE);
      PlaceLabel(ldLbl);
      addr := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(addr); ORL.EStr(" = ptr_add.iptr "); ORL.EReg(baseP); ORL.EStr(", "); ORL.EReg(iPtr); ORL.EStr(" [inbounds]"); ORL.ELn;
      chR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(chR); ORL.EStr(" = load.i8 "); ORL.EReg(addr); ORL.EStr(", align 1"); ORL.ELn;
      ORL.EStr("    store.i8 "); ORL.EReg(chR); ORL.EStr(", "); ORL.EReg(cP); ORL.EStr(", align 1"); ORL.ELn;
      EmitJump(afLbl);
      PlaceLabel(zrLbl);
      ORL.EStr("    store.i8 0, "); ORL.EReg(cP); ORL.EStr(", align 1"); ORL.ELn;
      EmitJump(afLbl);
      PlaceLabel(afLbl);
      chR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(chR); ORL.EStr(" = load.i8 "); ORL.EReg(cP); ORL.EStr(", align 1"); ORL.ELn
    ELSE
      addr := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(addr); ORL.EStr(" = ptr_add.iptr "); ORL.EReg(baseP); ORL.EStr(", "); ORL.EReg(iPtr); ORL.EStr(" [inbounds]"); ORL.ELn;
      chR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(chR); ORL.EStr(" = load.i8 "); ORL.EReg(addr); ORL.EStr(", align 1"); ORL.ELn;
      ORL.EStr("    store.i8 "); ORL.EReg(chR); ORL.EStr(", "); ORL.EReg(cP); ORL.EStr(", align 1"); ORL.ELn
    END ;
    RETURN chR
  END EmitStrChar;

  PROCEDURE StringRelation*(op: INTEGER; VAR x, y: Item);
    VAR px, py, idxSlot, idxP, iR, iPtr, cx, cy, neqC, zeroC, doneC, iNext, resR: LONGINT;
      loopLbl, stepLbl, endLbl: INTEGER;
      c1Slot, c2Slot, c1P, c2P, r1, r2, xBound, yBound: LONGINT;
      k, bx, by: INTEGER;
      c: BOOLEAN;
  BEGIN
    IF (x.mode = ORB.Const) & (y.mode = ORB.Const) &
       (x.type.form = ORB.String) & (y.type.form = ORB.String) &
       (x.strIdx >= 0) & (y.strIdx >= 0) THEN
      k := 0;
      IF k < x.b THEN bx := ORB.GetStrByte(x.strIdx, k) ELSE bx := 0 END ;
      IF k < y.b THEN by := ORB.GetStrByte(y.strIdx, k) ELSE by := 0 END ;
      WHILE (bx = by) & (bx # 0) DO
        INC(k);
        IF k < x.b THEN bx := ORB.GetStrByte(x.strIdx, k) ELSE bx := 0 END ;
        IF k < y.b THEN by := ORB.GetStrByte(y.strIdx, k) ELSE by := 0 END
      END ;
      IF op = ORS.eql THEN c := bx = by
      ELSIF op = ORS.neq THEN c := bx # by
      ELSIF op = ORS.lss THEN c := bx < by
      ELSIF op = ORS.leq THEN c := bx <= by
      ELSIF op = ORS.gtr THEN c := bx > by
      ELSE c := bx >= by
      END ;
      IF c THEN x.a := 1 ELSE x.a := 0 END ;
      x.mode := ORB.Const; x.type := ORB.boolType
    ELSE
      IF (x.mode = ORB.Const) & (x.type.form = ORB.String) & x.isHex THEN xBound := x.b
      ELSE xBound := -1
      END ;
      IF (y.mode = ORB.Const) & (y.type.form = ORB.String) & y.isHex THEN yBound := y.b
      ELSE yBound := -1
      END ;
      px := EmitAddr(x); py := EmitAddr(y);
      idxSlot := ORL.AllocFrame(4, 4);
      c1Slot := ORL.AllocFrame(1, 1);
      c2Slot := ORL.AllocFrame(1, 1);
      idxP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(idxP); ORL.EStr(" = ptr_add.iptr %fp, "); ORL.ELong(idxSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      ORL.EStr("    store.i32 0, "); ORL.EReg(idxP); ORL.EStr(", align 4"); ORL.ELn;

      loopLbl := ORL.NewLabel(); stepLbl := ORL.NewLabel(); endLbl := ORL.NewLabel();
      PlaceLabel(loopLbl);
      idxP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(idxP); ORL.EStr(" = ptr_add.iptr %fp, "); ORL.ELong(idxSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      iR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(iR); ORL.EStr(" = load.i32 "); ORL.EReg(idxP); ORL.EStr(", align 4"); ORL.ELn;
      iPtr := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(iPtr); ORL.EStr(" = icvt_s.iptr "); ORL.EReg(iR); ORL.ELn;
      cx := EmitStrChar(px, iR, iPtr, xBound, c1Slot);
      cy := EmitStrChar(py, iR, iPtr, yBound, c2Slot);
      neqC := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(neqC); ORL.EStr(" = cmp_ne.i8 "); ORL.EReg(cx); ORL.EStr(", "); ORL.EReg(cy); ORL.ELn;
      zeroC := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(zeroC); ORL.EStr(" = cmp_eq.i8 "); ORL.EReg(cx); ORL.EStr(", 0"); ORL.ELn;
      doneC := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(doneC); ORL.EStr(" = or.i8 "); ORL.EReg(neqC); ORL.EStr(", "); ORL.EReg(zeroC); ORL.ELn;
      ORL.EStr("    br "); ORL.EReg(doneC); ORL.EStr(", "); ORL.ELbl(endLbl); ORL.EStr(", "); ORL.ELbl(stepLbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE);

      PlaceLabel(stepLbl);
      iNext := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(iNext); ORL.EStr(" = add.i32 "); ORL.EReg(iR); ORL.EStr(", 1"); ORL.ELn;
      ORL.EStr("    store.i32 "); ORL.EReg(iNext); ORL.EStr(", "); ORL.EReg(idxP); ORL.EStr(", align 4"); ORL.ELn;
      EmitJump(loopLbl);

      PlaceLabel(endLbl);
      c1P := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(c1P); ORL.EStr(" = ptr_add.iptr %fp, "); ORL.ELong(c1Slot); ORL.EStr(" [inbounds]"); ORL.ELn;
      r1 := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r1); ORL.EStr(" = load.i8 "); ORL.EReg(c1P); ORL.EStr(", align 1"); ORL.ELn;
      c2P := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(c2P); ORL.EStr(" = ptr_add.iptr %fp, "); ORL.ELong(c2Slot); ORL.EStr(" [inbounds]"); ORL.ELn;
      r2 := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r2); ORL.EStr(" = load.i8 "); ORL.EReg(c2P); ORL.EStr(", align 1"); ORL.ELn;
      resR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(resR); ORL.EStr(" = ");
      EmitCmpOp(op, "i8", FALSE);
      ORL.EStr(" "); ORL.EReg(r1); ORL.EStr(", "); ORL.EReg(r2); ORL.ELn;
      x.mode := Reg; x.reg := resR; x.type := ORB.boolType
    END
  END StringRelation;

  (* ---- Assignments ---- *)

  PROCEDURE StrToChar*(VAR x: Item);
  BEGIN x.type := ORB.charType; x.mode := ORB.Const; x.a := x.r
  END StrToChar;

  PROCEDURE Store*(VAR x, y: Item);
    VAR vy, px, tr: LONGINT;
      ty: ARRAY 16 OF CHAR;
      al: LONGINT;
  BEGIN
    vy := LoadVal(y);
    px := EmitAddr(x);
    IF IsByteInt(x.type) THEN
      tr := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(tr); ORL.EStr(" = trunc.i8 "); ORL.EReg(vy); ORL.ELn;
      ORL.EStr("    store.i8 "); ORL.EReg(tr); ORL.EStr(", "); ORL.EReg(px);
      ORL.EStr(", align 1"); ORL.ELn
    ELSE
      IF (x.type.form = ORB.Addr) & (y.type.form = ORB.Int) THEN
        tr := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(tr); ORL.EStr(" = icvt_s.iptr "); ORL.EReg(vy); ORL.ELn;
        vy := tr
      ELSIF (x.type.form = ORB.Int) & (y.type.form = ORB.Addr) THEN
        tr := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(tr); ORL.EStr(" = icvt_u.i32 "); ORL.EReg(vy); ORL.ELn;
        vy := tr
      END ;
      ORL.PirTypeName(x.type, ty);
      al := ORB.TypeAlign(x.type);
      ORL.EStr("    store."); ORL.EStr(ty); ORL.EStr(" ");
      ORL.EReg(vy); ORL.EStr(", "); ORL.EReg(px);
      ORL.EStr(", align "); ORL.ELong(al); ORL.ELn
    END
  END Store;

  PROCEDURE StoreStruct*(VAR x, y: Item);
    VAR dp, sp, szR, lenR, lenPtr, szPtr, oob: LONGINT;
      badLbl, okLbl: INTEGER;
      al: LONGINT;
  BEGIN
    IF y.type.size # 0 THEN
      dp := EmitAddr(x); sp := EmitAddr(y);
      al := ORB.TypeAlign(x.type);
      IF (x.type.form = ORB.Array) & (x.type.len >= 0) THEN
        IF y.type.len >= 0 THEN
          IF x.type.size = y.type.size THEN
            szR := ORL.NewReg();
            ORL.EStr("    "); ORL.EReg(szR); ORL.EStr(" = const.iptr ");
            ORL.ELong(y.type.size); ORL.ELn;
            ORL.EStr("    memmove "); ORL.EReg(dp); ORL.EStr(", ");
            ORL.EReg(sp); ORL.EStr(", "); ORL.EReg(szR);
            ORL.EStr(", align "); ORL.ELong(al); ORL.ELn
          ELSE ORS.Mark("different length/size")
          END
        ELSE (* y is open array *)
          lenR := LoadOpenLen(y);
          IF check THEN
            oob := ORL.NewReg();
            ORL.EStr("    "); ORL.EReg(oob); ORL.EStr(" = cmp_gt_u.i32 ");
            ORL.EReg(lenR); ORL.EStr(", "); ORL.ELong(x.type.len); ORL.ELn;
            badLbl := ORL.NewLabel(); okLbl := ORL.NewLabel();
            ORL.EStr("    br "); ORL.EReg(oob); ORL.EStr(", ");
            ORL.ELbl(badLbl); ORL.EStr(", "); ORL.ELbl(okLbl); ORL.ELn;
            ORL.SetBlockTerm(TRUE);
            PlaceLabel(badLbl); EmitTrap(3);
            PlaceLabel(okLbl)
          END ;
          IF y.type.base.size # 0 THEN
            lenPtr := ORL.NewReg();
            ORL.EStr("    "); ORL.EReg(lenPtr); ORL.EStr(" = icvt_u.iptr "); ORL.EReg(lenR); ORL.ELn;
            IF y.type.base.size # 1 THEN
              szPtr := ORL.NewReg();
              ORL.EStr("    "); ORL.EReg(szPtr); ORL.EStr(" = mul.iptr ");
              ORL.EReg(lenPtr); ORL.EStr(", "); ORL.ELong(y.type.base.size); ORL.ELn
            ELSE
              szPtr := lenPtr
            END ;
            ORL.EStr("    memmove "); ORL.EReg(dp); ORL.EStr(", ");
            ORL.EReg(sp); ORL.EStr(", "); ORL.EReg(szPtr);
            ORL.EStr(", align "); ORL.ELong(al); ORL.ELn
          END
        END
      ELSIF x.type.form = ORB.Record THEN
        szR := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(szR); ORL.EStr(" = const.iptr ");
        ORL.ELong(x.type.size); ORL.ELn;
        ORL.EStr("    memmove "); ORL.EReg(dp); ORL.EStr(", ");
        ORL.EReg(sp); ORL.EStr(", "); ORL.EReg(szR);
        ORL.EStr(", align "); ORL.ELong(al); ORL.ELn
      ELSE ORS.Mark("inadmissible assignment")
      END
    END
  END StoreStruct;

  PROCEDURE CopyString*(VAR x, y: Item);
    VAR dp, sp, lenR, oob, szR: LONGINT;
      badLbl, okLbl: INTEGER;
  BEGIN
    dp := EmitAddr(x);
    IF x.type.len >= 0 THEN
      IF x.type.len < y.b THEN ORS.Mark("string too long") END
    ELSIF check THEN
      lenR := LoadOpenLen(x);
      oob := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(oob); ORL.EStr(" = cmp_lt_s.i32 ");
      ORL.EReg(lenR); ORL.EStr(", "); ORL.ELong(y.b); ORL.ELn;
      badLbl := ORL.NewLabel(); okLbl := ORL.NewLabel();
      ORL.EStr("    br "); ORL.EReg(oob); ORL.EStr(", ");
      ORL.ELbl(badLbl); ORL.EStr(", "); ORL.ELbl(okLbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE);
      PlaceLabel(badLbl); EmitTrap(3);
      PlaceLabel(okLbl)
    END ;
    sp := EmitAddr(y);
    szR := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(szR); ORL.EStr(" = const.iptr "); ORL.ELong(y.b); ORL.ELn;
    ORL.EStr("    memcpy "); ORL.EReg(dp); ORL.EStr(", "); ORL.EReg(sp);
    ORL.EStr(", "); ORL.EReg(szR); ORL.EStr(", align 1"); ORL.ELn
  END CopyString;

  (* ---- Call Stack & Parameters ---- *)

  PROCEDURE PushArg(r: LONGINT);
    VAR cf: INTEGER;
  BEGIN
    IF callTop > 0 THEN
      cf := callTop - 1;
      IF callStack[cf].nArgs < MaxArgs THEN
        callStack[cf].args[callStack[cf].nArgs] := r;
        INC(callStack[cf].nArgs)
      ELSE ORS.Mark("too many call arguments")
      END
    END
  END PushArg;

  PROCEDURE OpenArrayParam*(VAR x: Item);
    VAR p, lenR: LONGINT;
  BEGIN
    p := EmitAddr(x);
    lenR := LoadOpenLen(x);
    PushArg(p); PushArg(lenR)
  END OpenArrayParam;

  PROCEDURE VarParam*(VAR x: Item; ftype: ORB.Type);
    VAR p, lenR, tagR: LONGINT; xmd: INTEGER;
  BEGIN xmd := x.mode; p := EmitAddr(x);
    PushArg(p);
    IF (ftype.form = ORB.Array) & (ftype.len < 0) THEN
      lenR := LoadOpenLen(x);
      PushArg(lenR)
    ELSIF ftype.form = ORB.Record THEN
      IF (xmd = ORB.Par) OR ((xmd = RegI) & x.deref) THEN tagR := LoadRecTag(x)
      ELSE tagR := LoadTypTagAdr(x.type)
      END ;
      PushArg(tagR)
    END
  END VarParam;

  PROCEDURE ValueParam*(VAR x: Item; ftype: ORB.Type);
    VAR v, tr: LONGINT;
  BEGIN
    v := LoadVal(x);
    IF IsByteInt(ftype) THEN
      tr := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(tr); ORL.EStr(" = trunc.i8 "); ORL.EReg(v); ORL.ELn;
      v := tr
    ELSIF (ftype.form = ORB.Addr) & (x.type.form = ORB.Int) THEN
      tr := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(tr); ORL.EStr(" = icvt_s.iptr "); ORL.EReg(v); ORL.ELn;
      v := tr
    ELSIF (ftype.form = ORB.Int) & (x.type.form = ORB.Addr) THEN
      tr := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(tr); ORL.EStr(" = icvt_u.i32 "); ORL.EReg(v); ORL.ELn;
      v := tr
    END ;
    PushArg(v)
  END ValueParam;

  PROCEDURE StringParam*(VAR x: Item);
    VAR p, lenR: LONGINT;
  BEGIN
    p := EmitAddr(x);
    lenR := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(lenR); ORL.EStr(" = const.i32 "); ORL.ELong(x.b); ORL.ELn;
    PushArg(p); PushArg(lenR)
  END StringParam;

  PROCEDURE PrepCall*(VAR x: Item; VAR rx: LONGINT);
    VAR cf: INTEGER; fnR: LONGINT;
  BEGIN
    IF callTop >= MaxCalls THEN ORS.Mark("call nesting overflow"); rx := 0
    ELSE
      cf := callTop; INC(callTop); rx := cf;
      callStack[cf].nArgs := 0;
      callStack[cf].fnType := x.type;
      IF (x.mode = ORB.Const) & (x.obj # NIL) THEN
        callStack[cf].isIndirect := FALSE;
        callStack[cf].procObj := x.obj;
        callStack[cf].fnReg := x.a  (* nestedId if lev > 0 *)
      ELSE
        callStack[cf].isIndirect := TRUE;
        callStack[cf].procObj := NIL;
        fnR := LoadVal(x);
        callStack[cf].fnReg := fnR
      END
    END
  END PrepCall;

  PROCEDURE Call*(VAR x: Item; rx: LONGINT);
    VAR cf, i, sigId: INTEGER;
      resR, extR, isNil: LONGINT;
      badLbl, okLbl: INTEGER;
      hasRet: BOOLEAN;
      pObj: ORB.Object;
      retTyp: ORB.Type;
  BEGIN
    IF callTop > 0 THEN DEC(callTop) END ;
    cf := rx;
    retTyp := callStack[cf].fnType.base;
    hasRet := (retTyp # NIL) & (retTyp.form # ORB.NoTyp);
    ORL.EnsureOpenBlock;

    IF callStack[cf].isIndirect THEN
      IF check THEN
        isNil := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(isNil); ORL.EStr(" = cmp_eq.ptr ");
        ORL.EReg(callStack[cf].fnReg); ORL.EStr(", null"); ORL.ELn;
        badLbl := ORL.NewLabel(); okLbl := ORL.NewLabel();
        ORL.EStr("    br "); ORL.EReg(isNil); ORL.EStr(", ");
        ORL.ELbl(badLbl); ORL.EStr(", "); ORL.ELbl(okLbl); ORL.ELn;
        ORL.SetBlockTerm(TRUE);
        PlaceLabel(badLbl); EmitTrap(5);
        PlaceLabel(okLbl)
      END ;
      sigId := ORL.InternSig(callStack[cf].fnType.dsc, callStack[cf].fnType.nofpar, retTyp);
      IF hasRet THEN
        resR := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(resR); ORL.EStr(" = call_indirect @__sig_")
      ELSE
        resR := 0;
        ORL.EStr("    call_indirect @__sig_")
      END ;
      ORL.ELong(sigId); ORL.EStr(", "); ORL.EReg(callStack[cf].fnReg); ORL.EStr("(")
    ELSE
      pObj := callStack[cf].procObj;
      IF pObj.lev < 0 THEN ORL.EnsureExtFunc(-pObj.lev, pObj) END ;
      IF hasRet THEN
        resR := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(resR); ORL.EStr(" = call ")
      ELSE
        resR := 0;
        ORL.EStr("    call ")
      END ;
      IF pObj.lev < 0 THEN ORL.EProcSym(-pObj.lev, pObj.name, 0)
      ELSIF pObj.lev > 0 THEN ORL.EProcSym(0, pObj.name, pObj.val)
      ELSE ORL.EProcSym(0, pObj.name, 0)
      END ;
      ORL.EStr("(")
    END ;
    FOR i := 0 TO callStack[cf].nArgs - 1 DO
      IF i > 0 THEN ORL.EStr(", ") END ;
      ORL.EReg(callStack[cf].args[i])
    END ;
    ORL.EStr(")"); ORL.ELn;

    IF hasRet THEN
      IF IsByteInt(retTyp) THEN
        extR := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(extR); ORL.EStr(" = zext.i32 ");
        ORL.EReg(resR); ORL.ELn;
        resR := extR
      END ;
      x.mode := Reg; x.reg := resR; x.obj := NIL; x.deref := FALSE; x.rdo := FALSE
    END
  END Call;

  (* ---- Control Flow Helpers ---- *)

  PROCEDURE CondBranch*(VAR x: Item; trueLbl, falseLbl: INTEGER);
    VAR v: LONGINT;
  BEGIN
    IF x.mode = ORB.Const THEN
      IF x.a # 0 THEN EmitJump(trueLbl) ELSE EmitJump(falseLbl) END
    ELSE
      v := LoadVal(x);
      ORL.EnsureOpenBlock;
      ORL.EStr("    br "); ORL.EReg(v); ORL.EStr(", ");
      ORL.ELbl(trueLbl); ORL.EStr(", "); ORL.ELbl(falseLbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE)
    END
  END CondBranch;

  PROCEDURE ForInit*(VAR x, lo, hi: Item; step: LONGINT;
                     VAR hiSlot: LONGINT; VAR loopLbl, endLbl: INTEGER);
    VAR hiV, hiP, curV, cmpR, clamped: LONGINT;
      tmp: Item;
  BEGIN
    hiV := LoadVal(hi);
    IF IsByteInt(x.type) THEN
      IF step > 0 THEN
        cmpR := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(cmpR); ORL.EStr(" = cmp_gt_s.i32 ");
        ORL.EReg(hiV); ORL.EStr(", 255"); ORL.ELn;
        clamped := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(clamped); ORL.EStr(" = select.i32 ");
        ORL.EReg(cmpR); ORL.EStr(", 255, "); ORL.EReg(hiV); ORL.ELn;
        hiV := clamped
      ELSIF step < 0 THEN
        cmpR := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(cmpR); ORL.EStr(" = cmp_lt_s.i32 ");
        ORL.EReg(hiV); ORL.EStr(", 0"); ORL.ELn;
        clamped := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(clamped); ORL.EStr(" = select.i32 ");
        ORL.EReg(cmpR); ORL.EStr(", 0, "); ORL.EReg(hiV); ORL.ELn;
        hiV := clamped
      END
    END ;
    Store(x, lo);
    hiSlot := ORL.AllocFrame(4, 4);
    hiP := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(hiP); ORL.EStr(" = ptr_add.iptr %fp, ");
    ORL.ELong(hiSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
    ORL.EStr("    store.i32 "); ORL.EReg(hiV); ORL.EStr(", ");
    ORL.EReg(hiP); ORL.EStr(", align 4"); ORL.ELn;

    loopLbl := ORL.NewLabel();
    endLbl := ORL.NewLabel();
    IF step = 0 THEN
      ORS.Mark("zero increment");
      EmitJump(endLbl)
    ELSE
      tmp := x;
      curV := LoadVal(tmp);
      cmpR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(cmpR);
      IF step > 0 THEN ORL.EStr(" = cmp_le_s.i32 ")
      ELSE ORL.EStr(" = cmp_ge_s.i32 ")
      END ;
      ORL.EReg(curV); ORL.EStr(", "); ORL.EReg(hiV); ORL.ELn;
      ORL.EStr("    br "); ORL.EReg(cmpR); ORL.EStr(", ");
      ORL.ELbl(loopLbl); ORL.EStr(", "); ORL.ELbl(endLbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE)
    END ;
    PlaceLabel(loopLbl)
  END ForInit;

  PROCEDURE ForStep*(VAR x: Item; step, hiSlot: LONGINT; loopLbl, endLbl: INTEGER);
    VAR curV, hiP, hiR, rem, cmpR, nextV, absStep: LONGINT;
      stepLbl: INTEGER;
      tmp: Item;
  BEGIN
    IF step # 0 THEN
      tmp := x;
      curV := LoadVal(tmp);
      hiP := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(hiP); ORL.EStr(" = ptr_add.iptr %fp, ");
      ORL.ELong(hiSlot); ORL.EStr(" [inbounds]"); ORL.ELn;
      hiR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(hiR); ORL.EStr(" = load.i32 ");
      ORL.EReg(hiP); ORL.EStr(", align 4"); ORL.ELn;
      rem := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(rem); ORL.EStr(" = sub.i32 ");
      IF step > 0 THEN
        ORL.EReg(hiR); ORL.EStr(", "); ORL.EReg(curV); ORL.ELn;
        absStep := step
      ELSE
        ORL.EReg(curV); ORL.EStr(", "); ORL.EReg(hiR); ORL.ELn;
        IF step = -2147483647 - 1 THEN absStep := step ELSE absStep := -step END
      END ;
      cmpR := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(cmpR); ORL.EStr(" = cmp_ge_u.i32 ");
      ORL.EReg(rem); ORL.EStr(", "); ORL.ELong(absStep); ORL.ELn;
      stepLbl := ORL.NewLabel();
      ORL.EStr("    br "); ORL.EReg(cmpR); ORL.EStr(", ");
      ORL.ELbl(stepLbl); ORL.EStr(", "); ORL.ELbl(endLbl); ORL.ELn;
      ORL.SetBlockTerm(TRUE);
      PlaceLabel(stepLbl);
      nextV := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(nextV); ORL.EStr(" = add.i32 ");
      ORL.EReg(curV); ORL.EStr(", "); ORL.ELong(step); ORL.ELn;
      ClearItem(tmp); tmp.mode := Reg; tmp.reg := nextV; tmp.type := ORB.intType;
      Store(x, tmp);
      EmitJump(loopLbl)
    END ;
    PlaceLabel(endLbl)
  END ForStep;

  PROCEDURE EmitSwitch*(caseReg: LONGINT; n: INTEGER;
                        VAR tab: ARRAY OF CaseRange; elseLbl: INTEGER);
    VAR i: INTEGER;
  BEGIN
    ORL.EnsureOpenBlock;
    IF n = 0 THEN
      EmitJump(elseLbl)
    ELSE
      ORL.EStr("    switch.i32 "); ORL.EReg(caseReg); ORL.EStr(", ");
      ORL.ELbl(elseLbl); ORL.ELn;
      FOR i := 0 TO n - 1 DO
        IF tab[i].hi > tab[i].lo THEN
          ORL.EStr("        .range_s "); ORL.ELong(tab[i].lo);
          ORL.EStr(", "); ORL.ELong(tab[i].hi);
          ORL.EStr(", "); ORL.ELbl(tab[i].lbl); ORL.ELn
        ELSE
          ORL.EStr("        .case "); ORL.ELong(tab[i].lo);
          ORL.EStr(", "); ORL.ELbl(tab[i].lbl); ORL.ELn
        END
      END ;
      ORL.EStr("    .endswitch"); ORL.ELn;
      ORL.SetBlockTerm(TRUE)
    END
  END EmitSwitch;

  (* ---- Procedure Prologue & Epilogue ---- *)

  PROCEDURE NextNestedId*(): INTEGER;
  BEGIN INC(nestedCount); RETURN nestedCount
  END NextNestedId;

  PROCEDURE EnterProc*(proc: ORB.Object; locblksize: LONGINT; nestedId: INTEGER);
    VAR p: ORB.Object; idx: INTEGER;
      sp, sp2, frameSz: LONGINT;
      ty: ARRAY 16 OF CHAR;
      al: LONGINT;
  BEGIN
    inCode := TRUE;
    ORL.BeginFunc(proc, nestedId);
    ORL.SetEntryMode(TRUE);
    p := proc.type.dsc; idx := 0; frameSz := 0;
    WHILE p # NIL DO
      IF idx < proc.type.nofpar THEN
        IF (p.type.form = ORB.Array) & (p.type.len < 0) THEN
          frameSz := ORB.AlignUp(frameSz, ORB.PtrSize);
          p.val := frameSz;
          frameSz := ORB.AlignUp(frameSz + ORB.PtrSize, 4) + 4;
          sp := ORL.NewReg();
          IF p.val = 0 THEN
            ORL.EStr("    "); ORL.EReg(sp); ORL.EStr(" = copy.ptr %fp"); ORL.ELn
          ELSE
            ORL.EStr("    "); ORL.EReg(sp); ORL.EStr(" = ptr_add.iptr %fp, ");
            ORL.ELong(p.val); ORL.EStr(" [inbounds]"); ORL.ELn
          END ;
          ORL.EStr("    store.ptr %p"); ORL.ELong(idx); ORL.EStr(", ");
          ORL.EReg(sp); ORL.EStr(", align "); ORL.ELong(ORB.PtrSize); ORL.ELn;
          sp2 := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(sp2); ORL.EStr(" = ptr_add.iptr %fp, ");
          ORL.ELong(ORB.AlignUp(p.val + ORB.PtrSize, 4)); ORL.EStr(" [inbounds]"); ORL.ELn;
          ORL.EStr("    store.i32 %p"); ORL.ELong(idx); ORL.EStr("_len, ");
          ORL.EReg(sp2); ORL.EStr(", align 4"); ORL.ELn
        ELSIF p.type.form = ORB.Record THEN
          frameSz := ORB.AlignUp(frameSz, ORB.PtrSize);
          p.val := frameSz;
          frameSz := frameSz + 2 * ORB.PtrSize;
          sp := ORL.NewReg();
          IF p.val = 0 THEN
            ORL.EStr("    "); ORL.EReg(sp); ORL.EStr(" = copy.ptr %fp"); ORL.ELn
          ELSE
            ORL.EStr("    "); ORL.EReg(sp); ORL.EStr(" = ptr_add.iptr %fp, ");
            ORL.ELong(p.val); ORL.EStr(" [inbounds]"); ORL.ELn
          END ;
          ORL.EStr("    store.ptr %p"); ORL.ELong(idx); ORL.EStr(", ");
          ORL.EReg(sp); ORL.EStr(", align "); ORL.ELong(ORB.PtrSize); ORL.ELn;
          sp2 := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(sp2); ORL.EStr(" = ptr_add.iptr %fp, ");
          ORL.ELong(p.val + ORB.PtrSize); ORL.EStr(" [inbounds]"); ORL.ELn;
          ORL.EStr("    store.ptr %p"); ORL.ELong(idx); ORL.EStr("_tag, ");
          ORL.EReg(sp2); ORL.EStr(", align "); ORL.ELong(ORB.PtrSize); ORL.ELn
        ELSIF (p.class = ORB.Par) OR (p.type.form = ORB.Array) THEN
          sp := ORL.NewReg();
          p.val := -(sp + 1);
          ORL.EStr("    "); ORL.EReg(sp); ORL.EStr(" = alloca.ptr ");
          ORL.ELong(ORB.PtrSize); ORL.EStr(", align ");
          ORL.ELong(ORB.PtrSize); ORL.ELn;
          ORL.EStr("    store.ptr %p"); ORL.ELong(idx); ORL.EStr(", ");
          ORL.EReg(sp); ORL.EStr(", align "); ORL.ELong(ORB.PtrSize); ORL.ELn
        ELSE
          ORL.PirTypeName(p.type, ty);
          al := ORB.TypeAlign(p.type);
          IF al > ORB.PtrSize THEN al := ORB.PtrSize END ;
          sp := ORL.NewReg();
          p.val := -(sp + 1);
          ORL.EStr("    "); ORL.EReg(sp); ORL.EStr(" = alloca.ptr ");
          ORL.ELong(p.type.size); ORL.EStr(", align "); ORL.ELong(al); ORL.ELn;
          ORL.EStr("    store."); ORL.EStr(ty); ORL.EStr(" %p"); ORL.ELong(idx);
          ORL.EStr(", "); ORL.EReg(sp); ORL.EStr(", align ");
          ORL.ELong(ORB.TypeAlign(p.type)); ORL.ELn
        END ;
        INC(idx)
      ELSIF p.class = ORB.Var THEN
        IF ~(p.type.form IN {ORB.Array, ORB.Record}) THEN
          al := ORB.TypeAlign(p.type);
          IF al > ORB.PtrSize THEN al := ORB.PtrSize END ;
          sp := ORL.NewReg();
          p.val := -(sp + 1);
          ORL.EStr("    "); ORL.EReg(sp); ORL.EStr(" = alloca.ptr ");
          ORL.ELong(p.type.size); ORL.EStr(", align "); ORL.ELong(al); ORL.ELn
        ELSE
          al := ORB.TypeAlign(p.type);
          frameSz := ORB.AlignUp(frameSz, al);
          p.val := frameSz;
          frameSz := frameSz + p.type.size
        END
      END ;
      p := p.next
    END ;
    ORL.SetFrameSz(frameSz);
    ORL.SetEntryMode(FALSE)
  END EnterProc;

  PROCEDURE Return*(retTyp: ORB.Type; VAR x: Item);
    VAR v, tr: LONGINT;
  BEGIN
    IF (retTyp # NIL) & (retTyp.form # ORB.NoTyp) THEN
      v := LoadVal(x);
      IF IsByteInt(retTyp) THEN
        tr := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(tr); ORL.EStr(" = trunc.i8 "); ORL.EReg(v); ORL.ELn;
        v := tr
      ELSIF (retTyp.form = ORB.Addr) & (x.type.form = ORB.Int) THEN
        tr := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(tr); ORL.EStr(" = icvt_s.iptr "); ORL.EReg(v); ORL.ELn;
        v := tr
      ELSIF (retTyp.form = ORB.Int) & (x.type.form = ORB.Addr) THEN
        tr := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(tr); ORL.EStr(" = icvt_u.i32 "); ORL.EReg(v); ORL.ELn;
        v := tr
      END ;
      ORL.EnsureOpenBlock;
      ORL.EStr("    ret "); ORL.EReg(v); ORL.ELn;
      ORL.SetBlockTerm(TRUE);
      ORL.EndFunc(TRUE)
    ELSE
      IF ~ORL.blockTerm THEN
        ORL.EStr("    ret"); ORL.ELn;
        ORL.SetBlockTerm(TRUE)
      END ;
      ORL.EndFunc(FALSE)
    END ;
    inCode := FALSE
  END Return;

  (* ---- Standard Procedures ---- *)

  PROCEDURE Increment*(upordown: LONGINT; VAR x, y: Item);
    VAR px, oldV, bV, deltaV, newV, tr: LONGINT;
  BEGIN
    px := EmitAddr(x);
    IF y.type.form = ORB.NoTyp THEN
      ClearItem(y); y.mode := ORB.Const; y.type := ORB.intType; y.a := 1
    END ;
    IF IsByteInt(x.type) THEN
      bV := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(bV); ORL.EStr(" = load.i8 "); ORL.EReg(px); ORL.EStr(", align 1"); ORL.ELn;
      oldV := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(oldV); ORL.EStr(" = zext.i32 "); ORL.EReg(bV); ORL.ELn
    ELSE
      oldV := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(oldV); ORL.EStr(" = load.i32 "); ORL.EReg(px); ORL.EStr(", align 4"); ORL.ELn
    END ;
    deltaV := LoadVal(y);
    newV := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(newV);
    IF upordown = 0 THEN ORL.EStr(" = add.i32 ") ELSE ORL.EStr(" = sub.i32 ") END ;
    ORL.EReg(oldV); ORL.EStr(", "); ORL.EReg(deltaV); ORL.ELn;
    IF IsByteInt(x.type) THEN
      tr := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(tr); ORL.EStr(" = trunc.i8 "); ORL.EReg(newV); ORL.ELn;
      ORL.EStr("    store.i8 "); ORL.EReg(tr); ORL.EStr(", "); ORL.EReg(px); ORL.EStr(", align 1"); ORL.ELn
    ELSE
      ORL.EStr("    store.i32 "); ORL.EReg(newV); ORL.EStr(", "); ORL.EReg(px); ORL.EStr(", align 4"); ORL.ELn
    END
  END Increment;

  PROCEDURE Include*(inorex: LONGINT; VAR x, y: Item);
    VAR px, oldV, bitIdx, ok, idxM, rawMask, mask, nmask, newV: LONGINT;
  BEGIN
    px := EmitAddr(x);
    oldV := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(oldV); ORL.EStr(" = load.i32 "); ORL.EReg(px); ORL.EStr(", align 4"); ORL.ELn;
    bitIdx := LoadVal(y);
    ok := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(ok); ORL.EStr(" = cmp_lt_u.i32 "); ORL.EReg(bitIdx); ORL.EStr(", 32"); ORL.ELn;
    idxM := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(idxM); ORL.EStr(" = and.i32 "); ORL.EReg(bitIdx); ORL.EStr(", 31"); ORL.ELn;
    rawMask := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(rawMask); ORL.EStr(" = shl.i32 1, "); ORL.EReg(idxM); ORL.ELn;
    mask := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(mask); ORL.EStr(" = select.i32 ");
    ORL.EReg(ok); ORL.EStr(", "); ORL.EReg(rawMask); ORL.EStr(", 0"); ORL.ELn;
    IF inorex = 0 THEN
      newV := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(newV); ORL.EStr(" = or.i32 ");
      ORL.EReg(oldV); ORL.EStr(", "); ORL.EReg(mask); ORL.ELn
    ELSE
      nmask := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(nmask); ORL.EStr(" = xor.i32 "); ORL.EReg(mask); ORL.EStr(", -1"); ORL.ELn;
      newV := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(newV); ORL.EStr(" = and.i32 ");
      ORL.EReg(oldV); ORL.EStr(", "); ORL.EReg(nmask); ORL.ELn
    END ;
    ORL.EStr("    store.i32 "); ORL.EReg(newV); ORL.EStr(", "); ORL.EReg(px); ORL.EStr(", align 4"); ORL.ELn
  END Include;

  PROCEDURE Assert*(VAR x: Item);
    VAR okLbl, failLbl: INTEGER;
  BEGIN
    okLbl := ORL.NewLabel(); failLbl := ORL.NewLabel();
    CondBranch(x, okLbl, failLbl);
    PlaceLabel(failLbl);
    EmitTrap(7);
    PlaceLabel(okLbl)
  END Assert;

  PROCEDURE New*(VAR x: Item);
    VAR px, tdR, szR, newP: LONGINT;
  BEGIN
    ORL.EnsureRtFunc("OR__ORRT__New", "(%size: i32 signext, %td: ptr) : ptr");
    px := EmitAddr(x);
    tdR := LoadTypTagAdr(x.type.base);
    szR := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(szR); ORL.EStr(" = const.i32 ");
    ORL.ELong(x.type.base.size); ORL.ELn;
    newP := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(newP); ORL.EStr(" = call @OR__ORRT__New(");
    ORL.EReg(szR); ORL.EStr(", "); ORL.EReg(tdR); ORL.EStr(")"); ORL.ELn;
    ORL.EStr("    store.ptr "); ORL.EReg(newP); ORL.EStr(", "); ORL.EReg(px);
    ORL.EStr(", align "); ORL.ELong(ORB.PtrSize); ORL.ELn
  END New;

  PROCEDURE Pack*(VAR x, y: Item);
    VAR px, vx, vy, bits, sign, eraw, e0, gtMax, hiC, ltMin, vyC, exp: LONGINT;
      mant, sh, norm, infBits, isUnder, isOver, tmp1, rbits, rf, isZ, res: LONGINT;
  BEGIN
    px := EmitAddr(x);
    vx := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(vx); ORL.EStr(" = load.f32 "); ORL.EReg(px); ORL.EStr(", align 4"); ORL.ELn;
    vy := LoadVal(y);
    isZ := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(isZ); ORL.EStr(" = fcmp_oeq.f32 "); ORL.EReg(vx); ORL.EStr(", 0.0"); ORL.ELn;
    bits := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(bits); ORL.EStr(" = bitcast.i32 "); ORL.EReg(vx); ORL.ELn;
    sign := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(sign); ORL.EStr(" = and.i32 "); ORL.EReg(bits); ORL.EStr(", -2147483648"); ORL.ELn;
    eraw := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(eraw); ORL.EStr(" = shr.i32 "); ORL.EReg(bits); ORL.EStr(", 23"); ORL.ELn;
    e0 := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(e0); ORL.EStr(" = and.i32 "); ORL.EReg(eraw); ORL.EStr(", 255"); ORL.ELn;
    gtMax := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(gtMax); ORL.EStr(" = cmp_gt_s.i32 "); ORL.EReg(vy); ORL.EStr(", 255"); ORL.ELn;
    hiC := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(hiC); ORL.EStr(" = select.i32 "); ORL.EReg(gtMax); ORL.EStr(", 255, "); ORL.EReg(vy); ORL.ELn;
    ltMin := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(ltMin); ORL.EStr(" = cmp_lt_s.i32 "); ORL.EReg(hiC); ORL.EStr(", -255"); ORL.ELn;
    vyC := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(vyC); ORL.EStr(" = select.i32 "); ORL.EReg(ltMin); ORL.EStr(", -255, "); ORL.EReg(hiC); ORL.ELn;
    exp := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(exp); ORL.EStr(" = add.i32 "); ORL.EReg(e0); ORL.EStr(", "); ORL.EReg(vyC); ORL.ELn;
    mant := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(mant); ORL.EStr(" = and.i32 "); ORL.EReg(bits); ORL.EStr(", -2139095041"); ORL.ELn;
    sh := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(sh); ORL.EStr(" = shl.i32 "); ORL.EReg(exp); ORL.EStr(", 23"); ORL.ELn;
    norm := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(norm); ORL.EStr(" = or.i32 "); ORL.EReg(mant); ORL.EStr(", "); ORL.EReg(sh); ORL.ELn;
    infBits := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(infBits); ORL.EStr(" = or.i32 "); ORL.EReg(sign); ORL.EStr(", 2139095040"); ORL.ELn;
    isOver := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(isOver); ORL.EStr(" = cmp_ge_s.i32 "); ORL.EReg(exp); ORL.EStr(", 255"); ORL.ELn;
    tmp1 := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(tmp1); ORL.EStr(" = select.i32 "); ORL.EReg(isOver); ORL.EStr(", "); ORL.EReg(infBits); ORL.EStr(", "); ORL.EReg(norm); ORL.ELn;
    isUnder := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(isUnder); ORL.EStr(" = cmp_le_s.i32 "); ORL.EReg(exp); ORL.EStr(", 0"); ORL.ELn;
    rbits := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(rbits); ORL.EStr(" = select.i32 "); ORL.EReg(isUnder); ORL.EStr(", "); ORL.EReg(sign); ORL.EStr(", "); ORL.EReg(tmp1); ORL.ELn;
    rf := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(rf); ORL.EStr(" = bitcast.f32 "); ORL.EReg(rbits); ORL.ELn;
    res := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(res); ORL.EStr(" = select.f32 "); ORL.EReg(isZ);
    ORL.EStr(", "); ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(rf); ORL.ELn;
    ORL.EStr("    store.f32 "); ORL.EReg(res); ORL.EStr(", "); ORL.EReg(px); ORL.EStr(", align 4"); ORL.ELn
  END Pack;

  PROCEDURE Unpk*(VAR x, y: Item);
    VAR px, py, vx, isZ, bits, eraw, emask, e0, eRes, esh, mbits, mf, mRes: LONGINT;
  BEGIN
    px := EmitAddr(x); py := EmitAddr(y);
    vx := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(vx); ORL.EStr(" = load.f32 "); ORL.EReg(px); ORL.EStr(", align 4"); ORL.ELn;
    isZ := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(isZ); ORL.EStr(" = fcmp_oeq.f32 "); ORL.EReg(vx); ORL.EStr(", 0.0"); ORL.ELn;
    bits := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(bits); ORL.EStr(" = bitcast.i32 "); ORL.EReg(vx); ORL.ELn;
    eraw := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(eraw); ORL.EStr(" = shr.i32 "); ORL.EReg(bits); ORL.EStr(", 23"); ORL.ELn;
    emask := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(emask); ORL.EStr(" = and.i32 "); ORL.EReg(eraw); ORL.EStr(", 255"); ORL.ELn;
    e0 := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(e0); ORL.EStr(" = sub.i32 "); ORL.EReg(emask); ORL.EStr(", 127"); ORL.ELn;
    eRes := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(eRes); ORL.EStr(" = select.i32 "); ORL.EReg(isZ);
    ORL.EStr(", 0, "); ORL.EReg(e0); ORL.ELn;
    ORL.EStr("    store.i32 "); ORL.EReg(eRes); ORL.EStr(", "); ORL.EReg(py); ORL.EStr(", align 4"); ORL.ELn;
    esh := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(esh); ORL.EStr(" = shl.i32 "); ORL.EReg(e0); ORL.EStr(", 23"); ORL.ELn;
    mbits := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(mbits); ORL.EStr(" = sub.i32 "); ORL.EReg(bits); ORL.EStr(", "); ORL.EReg(esh); ORL.ELn;
    mf := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(mf); ORL.EStr(" = bitcast.f32 "); ORL.EReg(mbits); ORL.ELn;
    mRes := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(mRes); ORL.EStr(" = select.f32 "); ORL.EReg(isZ);
    ORL.EStr(", "); ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(mf); ORL.ELn;
    ORL.EStr("    store.f32 "); ORL.EReg(mRes); ORL.EStr(", "); ORL.EReg(px); ORL.EStr(", align 4"); ORL.ELn
  END Unpk;

  PROCEDURE ToPtr(VAR x: Item): LONGINT;
    VAR v, p, ip: LONGINT;
  BEGIN
    v := LoadVal(x);
    IF x.type.form IN {ORB.Pointer, ORB.NilTyp, ORB.Proc} THEN
      p := v
    ELSIF x.type.form = ORB.Addr THEN
      p := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = inttoptr.ptr "); ORL.EReg(v); ORL.ELn
    ELSE
      ip := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(ip); ORL.EStr(" = icvt_u.iptr "); ORL.EReg(v); ORL.ELn;
      p := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = inttoptr.ptr "); ORL.EReg(ip); ORL.ELn
    END ;
    RETURN p
  END ToPtr;

  PROCEDURE Get*(VAR x, y: Item);
    VAR srcP, v, b: LONGINT; tmp: Item;
  BEGIN
    srcP := ToPtr(x);
    ClearItem(tmp); tmp.mode := RegI; tmp.reg := srcP; tmp.type := y.type; tmp.a := 0;
    IF y.type.form = ORB.Bool THEN
      v := LoadVal(tmp);
      b := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(b); ORL.EStr(" = cmp_ne.i8 "); ORL.EReg(v); ORL.EStr(", 0"); ORL.ELn;
      tmp.mode := Reg; tmp.reg := b
    END ;
    Store(y, tmp)
  END Get;

  PROCEDURE Put*(VAR x, y: Item);
    VAR dstP: LONGINT; tmp: Item;
  BEGIN
    dstP := ToPtr(x);
    ClearItem(tmp); tmp.mode := RegI; tmp.reg := dstP; tmp.type := y.type; tmp.a := 0;
    Store(tmp, y)
  END Put;

  PROCEDURE Copy*(VAR x, y, z: Item);
    VAR sp, dp, cnt, pos, clamped, cptr, bptr: LONGINT;
  BEGIN
    sp := ToPtr(x); dp := ToPtr(y); cnt := LoadVal(z);
    pos := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(pos); ORL.EStr(" = cmp_gt_s.i32 "); ORL.EReg(cnt); ORL.EStr(", 0"); ORL.ELn;
    clamped := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(clamped); ORL.EStr(" = select.i32 ");
    ORL.EReg(pos); ORL.EStr(", "); ORL.EReg(cnt); ORL.EStr(", 0"); ORL.ELn;
    cptr := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(cptr); ORL.EStr(" = icvt_u.iptr "); ORL.EReg(clamped); ORL.ELn;
    bptr := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(bptr); ORL.EStr(" = mul.iptr "); ORL.EReg(cptr); ORL.EStr(", 4"); ORL.ELn;
    ORL.EStr("    memmove "); ORL.EReg(dp); ORL.EStr(", "); ORL.EReg(sp);
    ORL.EStr(", "); ORL.EReg(bptr); ORL.EStr(", align 1"); ORL.ELn
  END Copy;

  (* ---- Standard Functions ---- *)

  PROCEDURE Abs*(VAR x: Item);
    VAR v, r: LONGINT;
  BEGIN
    IF x.mode = ORB.Const THEN
      IF x.type.form = ORB.Real THEN
        x.a := SYSTEM.VAL(LONGINT, ABS(SYSTEM.VAL(REAL, x.a)))
      ELSE x.a := ABS(x.a)
      END
    ELSE
      v := LoadVal(x); r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r);
      IF x.type.form = ORB.Real THEN ORL.EStr(" = fabs.f32 ")
      ELSE ORL.EStr(" = abs.i32 ")
      END ;
      ORL.EReg(v); ORL.ELn;
      x.mode := Reg; x.reg := r
    END
  END Abs;

  PROCEDURE Odd*(VAR x: Item);
    VAR v, b, r: LONGINT;
  BEGIN
    IF x.mode = ORB.Const THEN
      IF ODD(x.a) THEN x.a := 1 ELSE x.a := 0 END
    ELSE
      v := LoadVal(x);
      b := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(b); ORL.EStr(" = and.i32 "); ORL.EReg(v); ORL.EStr(", 1"); ORL.ELn;
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = cmp_ne.i32 "); ORL.EReg(b); ORL.EStr(", 0"); ORL.ELn;
      x.mode := Reg; x.reg := r
    END ;
    x.type := ORB.boolType
  END Odd;

  PROCEDURE Floor*(VAR x: Item);
    VAR v, fl, r: LONGINT;
  BEGIN
    IF x.mode = ORB.Const THEN
      x.a := FLOOR(SYSTEM.VAL(REAL, x.a))
    ELSE
      v := LoadVal(x);
      fl := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(fl); ORL.EStr(" = floor.f32 "); ORL.EReg(v); ORL.ELn;
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = fptosi.i32 "); ORL.EReg(fl); ORL.ELn;
      x.mode := Reg; x.reg := r
    END ;
    x.type := ORB.intType
  END Floor;

  PROCEDURE Float*(VAR x: Item);
    VAR v, r: LONGINT;
  BEGIN
    IF x.mode = ORB.Const THEN
      x.a := SYSTEM.VAL(LONGINT, FLT(x.a))
    ELSE
      v := LoadVal(x);
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = sitofp.f32 "); ORL.EReg(v); ORL.ELn;
      x.mode := Reg; x.reg := r
    END ;
    x.type := ORB.realType
  END Float;

  PROCEDURE Ord*(VAR x: Item);
    VAR v, r: LONGINT;
  BEGIN
    IF x.mode = ORB.Const THEN
      (* already holds integer ordinal *)
    ELSE
      v := LoadVal(x);
      IF x.type.form IN {ORB.Char, ORB.Bool} THEN
        r := ORL.NewReg();
        ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = zext.i32 "); ORL.EReg(v); ORL.ELn;
        x.mode := Reg; x.reg := r
      END
    END ;
    x.type := ORB.intType
  END Ord;

  PROCEDURE Chr*(VAR x: Item);
    VAR v, r: LONGINT;
  BEGIN
    IF x.mode = ORB.Const THEN
      x.a := x.a MOD 256
    ELSE
      v := LoadVal(x);
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = trunc.i8 "); ORL.EReg(v); ORL.ELn;
      x.mode := Reg; x.reg := r
    END ;
    x.type := ORB.charType
  END Chr;

  PROCEDURE Len*(VAR x: Item);
    VAR r: LONGINT;
  BEGIN
    IF x.type.len >= 0 THEN
      x.mode := ORB.Const; x.a := x.type.len
    ELSE
      r := LoadOpenLen(x);
      x.mode := Reg; x.reg := r
    END ;
    x.type := ORB.intType
  END Len;

  PROCEDURE Shift*(fct: LONGINT; VAR x, y: Item);
    VAR vx, vy, r: LONGINT;
  BEGIN
    IF (x.mode = ORB.Const) & (y.mode = ORB.Const) THEN
      IF fct = 0 THEN x.a := LSL(x.a, y.a)
      ELSIF fct = 1 THEN x.a := ASR(x.a, y.a)
      ELSE x.a := ROR(x.a, y.a)
      END
    ELSE
      vx := LoadVal(x); vy := LoadVal(y);
      r := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(r);
      IF fct = 0 THEN ORL.EStr(" = shl.i32 ")
      ELSIF fct = 1 THEN ORL.EStr(" = sar.i32 ")
      ELSE ORL.EStr(" = rotr.i32 ")
      END ;
      ORL.EReg(vx); ORL.EStr(", "); ORL.EReg(vy); ORL.ELn;
      x.mode := Reg; x.reg := r
    END ;
    IF x.type.form = ORB.Int THEN x.type := ORB.intType END
  END Shift;

  PROCEDURE Bit*(VAR x, y: Item);
    VAR p, w, bitIdx, sh, b, r: LONGINT;
  BEGIN
    p := ToPtr(x);
    w := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(w); ORL.EStr(" = load.i32 "); ORL.EReg(p); ORL.EStr(", align 4"); ORL.ELn;
    bitIdx := LoadVal(y);
    sh := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(sh); ORL.EStr(" = shr.i32 "); ORL.EReg(w); ORL.EStr(", "); ORL.EReg(bitIdx); ORL.ELn;
    b := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(b); ORL.EStr(" = and.i32 "); ORL.EReg(sh); ORL.EStr(", 1"); ORL.ELn;
    r := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = cmp_ne.i32 "); ORL.EReg(b); ORL.EStr(", 0"); ORL.ELn;
    x.mode := Reg; x.reg := r; x.type := ORB.boolType
  END Bit;

  PROCEDURE Adr*(VAR x: Item);
    VAR p, r: LONGINT;
  BEGIN
    IF x.mode IN {ORB.Var, ORB.Par, RegI} THEN
      p := EmitAddr(x)
    ELSIF (x.mode = ORB.Const) & ((x.type.form = ORB.Proc) OR (x.type.form = ORB.String)) THEN
      p := EmitAddr(x)
    ELSE ORS.Mark("not addressable"); p := ORL.NewReg();
      ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = const.ptr null"); ORL.ELn
    END ;
    r := ORL.NewReg();
    ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = ptrtoint.iptr "); ORL.EReg(p); ORL.ELn;
    x.mode := Reg; x.reg := r; x.type := ORB.addrType
  END Adr;

  PROCEDURE SysVal*(VAR x: Item; dstTyp: ORB.Type);
    VAR v, r, tmp, p, slot, sz: LONGINT;
      sf, df: INTEGER;
      ty: ARRAY 16 OF CHAR;
  BEGIN
    sf := x.type.form; df := dstTyp.form;
    IF (x.mode = ORB.Const) &
       (sf IN {ORB.Int, ORB.Real, ORB.Set, ORB.Char, ORB.Bool, ORB.Addr}) &
       (df IN {ORB.Int, ORB.Real, ORB.Set, ORB.Char, ORB.Bool, ORB.Addr}) &
       ~((df = ORB.Addr) & (sf # ORB.Addr) & (x.a < 0)) THEN
      IF IsByteInt(dstTyp) OR (df = ORB.Char) THEN
        x.a := x.a MOD 256
      ELSIF df = ORB.Bool THEN
        IF (x.a MOD 256) # 0 THEN x.a := 1 ELSE x.a := 0 END
      END ;
      x.type := dstTyp
    ELSIF (sf IN {ORB.Array, ORB.Record, ORB.String}) OR (df IN {ORB.Array, ORB.Record}) THEN
      IF df IN {ORB.Array, ORB.Record} THEN
        IF (x.mode IN {ORB.Var, ORB.Par, RegI}) OR ((x.mode = ORB.Const) & (sf = ORB.String)) THEN
          p := EmitAddr(x)
        ELSE
          sz := dstTyp.size;
          IF x.type.size > sz THEN sz := x.type.size END ;
          slot := ORL.AllocFrame(sz, 8);
          p := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = ptr_add.iptr %fp, ");
          ORL.ELong(slot); ORL.EStr(" [inbounds]"); ORL.ELn;
          tmp := LoadVal(x);
          IF IsByteInt(x.type) THEN
            r := ORL.NewReg();
            ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = trunc.i8 "); ORL.EReg(tmp); ORL.ELn;
            ORL.EStr("    store.i8 "); ORL.EReg(r); ORL.EStr(", "); ORL.EReg(p); ORL.EStr(", align 1"); ORL.ELn
          ELSE
            ORL.PirTypeName(x.type, ty);
            ORL.EStr("    store."); ORL.EStr(ty); ORL.EStr(" ");
            ORL.EReg(tmp); ORL.EStr(", "); ORL.EReg(p); ORL.EStr(", align 1"); ORL.ELn
          END
        END ;
        x.mode := RegI; x.reg := p; x.a := 0; x.b := 0; x.deref := FALSE; x.obj := NIL; x.type := dstTyp
      ELSE
        p := EmitAddr(x);
        IF IsByteInt(dstTyp) THEN
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = load.i8 "); ORL.EReg(p); ORL.EStr(", align 1"); ORL.ELn;
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = zext.i32 "); ORL.EReg(tmp); ORL.ELn
        ELSE
          ORL.PirTypeName(dstTyp, ty);
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = load."); ORL.EStr(ty);
          ORL.EStr(" "); ORL.EReg(p); ORL.EStr(", align 1"); ORL.ELn;
          IF df = ORB.Bool THEN
            tmp := ORL.NewReg();
            ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = cmp_ne.i8 "); ORL.EReg(r); ORL.EStr(", 0"); ORL.ELn;
            r := tmp
          END
        END ;
        x.mode := Reg; x.reg := r; x.deref := FALSE; x.obj := NIL; x.type := dstTyp
      END
    ELSE
      v := LoadVal(x);
      IF df = ORB.Real THEN
        IF sf = ORB.Real THEN r := v
        ELSIF sf IN {ORB.Int, ORB.Set} THEN
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = bitcast.f32 "); ORL.EReg(v); ORL.ELn
        ELSIF sf IN {ORB.Char, ORB.Bool} THEN
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = zext.i32 "); ORL.EReg(v); ORL.ELn;
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = bitcast.f32 "); ORL.EReg(tmp); ORL.ELn
        ELSIF sf = ORB.Addr THEN
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = icvt_u.i32 "); ORL.EReg(v); ORL.ELn;
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = bitcast.f32 "); ORL.EReg(tmp); ORL.ELn
        ELSE (* Pointer, Proc, NilTyp *)
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = ptrtoint.iptr "); ORL.EReg(v); ORL.ELn;
          p := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = icvt_u.i32 "); ORL.EReg(tmp); ORL.ELn;
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = bitcast.f32 "); ORL.EReg(p); ORL.ELn
        END
      ELSIF df IN {ORB.Char, ORB.Bool} THEN
        IF sf IN {ORB.Char, ORB.Bool} THEN r := v
        ELSIF sf IN {ORB.Int, ORB.Set} THEN
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = trunc.i8 "); ORL.EReg(v); ORL.ELn
        ELSIF sf = ORB.Real THEN
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = bitcast.i32 "); ORL.EReg(v); ORL.ELn;
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = trunc.i8 "); ORL.EReg(tmp); ORL.ELn
        ELSIF sf = ORB.Addr THEN
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = icvt_u.i8 "); ORL.EReg(v); ORL.ELn
        ELSE (* Pointer, Proc, NilTyp *)
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = ptrtoint.iptr "); ORL.EReg(v); ORL.ELn;
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = icvt_u.i8 "); ORL.EReg(tmp); ORL.ELn
        END ;
        IF (df = ORB.Bool) & (sf # ORB.Bool) THEN
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = cmp_ne.i8 "); ORL.EReg(r); ORL.EStr(", 0"); ORL.ELn;
          r := tmp
        END
      ELSIF df = ORB.Addr THEN
        IF sf = ORB.Addr THEN r := v
        ELSIF sf IN {ORB.Pointer, ORB.Proc, ORB.NilTyp} THEN
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = ptrtoint.iptr "); ORL.EReg(v); ORL.ELn
        ELSIF sf = ORB.Real THEN
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = bitcast.i32 "); ORL.EReg(v); ORL.ELn;
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = icvt_u.iptr "); ORL.EReg(tmp); ORL.ELn
        ELSE (* Int, Set, Char, Bool *)
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = icvt_u.iptr "); ORL.EReg(v); ORL.ELn
        END
      ELSIF df IN {ORB.Pointer, ORB.Proc, ORB.NilTyp} THEN
        IF sf IN {ORB.Pointer, ORB.Proc, ORB.NilTyp} THEN r := v
        ELSIF sf = ORB.Addr THEN
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = inttoptr.ptr "); ORL.EReg(v); ORL.ELn
        ELSIF sf = ORB.Real THEN
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = bitcast.i32 "); ORL.EReg(v); ORL.ELn;
          p := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(p); ORL.EStr(" = icvt_u.iptr "); ORL.EReg(tmp); ORL.ELn;
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = inttoptr.ptr "); ORL.EReg(p); ORL.ELn
        ELSE (* Int, Set, Char, Bool *)
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = icvt_u.iptr "); ORL.EReg(v); ORL.ELn;
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = inttoptr.ptr "); ORL.EReg(tmp); ORL.ELn
        END
      ELSE (* df IN {ORB.Int, ORB.Set} including BYTE *)
        IF sf IN {ORB.Int, ORB.Set} THEN r := v
        ELSIF sf = ORB.Real THEN
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = bitcast.i32 "); ORL.EReg(v); ORL.ELn
        ELSIF sf IN {ORB.Char, ORB.Bool} THEN
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = zext.i32 "); ORL.EReg(v); ORL.ELn
        ELSIF sf = ORB.Addr THEN
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = icvt_u.i32 "); ORL.EReg(v); ORL.ELn
        ELSE (* Pointer, Proc, NilTyp *)
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = ptrtoint.iptr "); ORL.EReg(v); ORL.ELn;
          r := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(r); ORL.EStr(" = icvt_u.i32 "); ORL.EReg(tmp); ORL.ELn
        END ;
        IF IsByteInt(dstTyp) & ~IsByteInt(x.type) & ~(sf IN {ORB.Char, ORB.Bool}) THEN
          tmp := ORL.NewReg();
          ORL.EStr("    "); ORL.EReg(tmp); ORL.EStr(" = and.i32 "); ORL.EReg(r); ORL.EStr(", 255"); ORL.ELn;
          r := tmp
        END
      END ;
      x.mode := Reg; x.reg := r; x.deref := FALSE; x.obj := NIL; x.type := dstTyp
    END
  END SysVal;

  (* ---- Module Lifecycle ---- *)

  PROCEDURE Open*(modName: ARRAY OF CHAR);
  BEGIN
    curLev := 0; tdCount := 0; nestedCount := 0; callTop := 0; check := TRUE; inCode := FALSE;
    ORL.Init(modName)
  END Open;

  PROCEDURE Header*;
  BEGIN inCode := TRUE; ORL.BeginInitFunc
  END Header;

  PROCEDURE Close*(outPath: ARRAY OF CHAR; glbSize: LONGINT; emitMain: BOOLEAN);
  BEGIN
    IF ~ORL.blockTerm THEN
      ORL.EStr("    ret"); ORL.ELn;
      ORL.SetBlockTerm(TRUE)
    END ;
    ORL.EndFunc(FALSE);
    inCode := FALSE;
    ORL.OutPirFile(outPath, glbSize, emitMain)
  END Close;

BEGIN curLev := 0; tdCount := 0; nestedCount := 0; callTop := 0; check := TRUE; inCode := FALSE
END ORG.
