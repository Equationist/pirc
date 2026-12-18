MODULE ORP; (* N. Wirth 1.7.97 / 17.9.2018  Oberon-07 parser *)
            (* Refactored for PIR v1.0.0 CLI compiler, 2026  *)
  IMPORT Texts, Oberon, ORS, ORB, ORL, ORG;

  TYPE
    PtrBase = POINTER TO PtrBaseDesc;
    PtrBaseDesc = RECORD
      name: ORS.Ident;
      type: ORB.Type;
      next: PtrBase
    END ;

  VAR
    sym: INTEGER;
    dc: LONGINT;
    level, exno: INTEGER;
    newSF: BOOLEAN;
    expression: PROCEDURE (VAR x: ORG.Item);
    Type: PROCEDURE (VAR type: ORB.Type);
    FormalType: PROCEDURE (VAR typ: ORB.Type; dim: INTEGER);
    modid: ORS.Ident;
    pbsList: PtrBase;
    dummy: ORB.Object;
    W: Texts.Writer;

  PROCEDURE Check(s: INTEGER; msg: ARRAY OF CHAR);
  BEGIN
    IF sym = s THEN ORS.Get(sym) ELSE ORS.Mark(msg) END
  END Check;

  PROCEDURE qualident(VAR obj: ORB.Object);
  BEGIN obj := ORB.thisObj(); ORS.Get(sym);
    IF obj = NIL THEN ORS.Mark("undef"); obj := dummy END ;
    IF (sym = ORS.period) & (obj.class = ORB.Mod) THEN
      ORS.Get(sym);
      IF sym = ORS.ident THEN obj := ORB.thisimport(obj); ORS.Get(sym);
        IF obj = NIL THEN ORS.Mark("undef"); obj := dummy END
      ELSE ORS.Mark("identifier expected"); obj := dummy
      END
    END
  END qualident;

  PROCEDURE CheckBool(VAR x: ORG.Item);
  BEGIN
    IF x.type.form # ORB.Bool THEN ORS.Mark("not Boolean"); x.type := ORB.boolType END
  END CheckBool;

  PROCEDURE CheckInt(VAR x: ORG.Item);
  BEGIN
    IF x.type.form # ORB.Int THEN ORS.Mark("not Integer"); x.type := ORB.intType END
  END CheckInt;

  PROCEDURE CheckIntOrAddr(VAR x: ORG.Item);
  BEGIN
    IF ~(x.type.form IN {ORB.Int, ORB.Addr}) THEN
      ORS.Mark("not Integer or Address"); x.type := ORB.intType
    END
  END CheckIntOrAddr;

  PROCEDURE CheckSysAddr(VAR x: ORG.Item);
  BEGIN
    IF ~(x.type.form IN {ORB.Int, ORB.Addr, ORB.Pointer}) THEN
      ORS.Mark("not Integer or Address"); x.type := ORB.intType
    END
  END CheckSysAddr;

  PROCEDURE CheckReal(VAR x: ORG.Item);
  BEGIN
    IF x.type.form # ORB.Real THEN ORS.Mark("not Real"); x.type := ORB.realType END
  END CheckReal;

  PROCEDURE CheckSet(VAR x: ORG.Item);
  BEGIN
    IF x.type.form # ORB.Set THEN ORS.Mark("not Set"); x.type := ORB.setType END
  END CheckSet;

  PROCEDURE CheckSetVal(VAR x: ORG.Item);
  BEGIN
    IF x.type.form # ORB.Int THEN ORS.Mark("not Int"); x.type := ORB.intType
    ELSIF x.mode = ORB.Const THEN
      IF (x.a < 0) OR (x.a >= 32) THEN ORS.Mark("invalid set") END
    END
  END CheckSetVal;

  PROCEDURE CheckConst(VAR x: ORG.Item);
  BEGIN
    IF x.mode # ORB.Const THEN ORS.Mark("not a constant"); x.mode := ORB.Const END
  END CheckConst;

  PROCEDURE CheckReadOnly(VAR x: ORG.Item);
  BEGIN
    IF x.rdo THEN ORS.Mark("read-only") END
  END CheckReadOnly;

  PROCEDURE CheckVar(VAR x: ORG.Item);
  BEGIN
    IF ~(x.mode IN {ORB.Var, ORB.Par, ORG.RegI}) THEN ORS.Mark("not a variable") END ;
    CheckReadOnly(x)
  END CheckVar;

  PROCEDURE CheckExport(VAR expo: BOOLEAN);
  BEGIN
    IF sym = ORS.times THEN
      expo := TRUE; ORS.Get(sym);
      IF level # 0 THEN ORS.Mark("remove asterisk") END
    ELSE expo := FALSE
    END
  END CheckExport;

  PROCEDURE IsExtension(t0, t1: ORB.Type): BOOLEAN;
  BEGIN (* t1 is an extension of t0 *)
    RETURN (t0 = t1) OR (t1 # NIL) & IsExtension(t0, t1.base)
  END IsExtension;

  (* ---- Expressions ---- *)

  PROCEDURE TypeTest(VAR x: ORG.Item; T: ORB.Type; guard: BOOLEAN);
    VAR xt: ORB.Type;
  BEGIN xt := x.type;
    IF (T.form = xt.form) & ((T.form = ORB.Pointer) OR (T.form = ORB.Record) & ((x.mode = ORB.Par) OR x.deref)) THEN
      WHILE (xt # T) & (xt # NIL) DO xt := xt.base END ;
      IF xt # T THEN xt := x.type;
        IF xt.form = ORB.Pointer THEN
          IF IsExtension(xt.base, T.base) THEN ORG.TypeTest(x, T.base, FALSE, guard); x.type := T
          ELSE ORS.Mark("not an extension")
          END
        ELSIF (xt.form = ORB.Record) & ((x.mode = ORB.Par) OR x.deref) THEN
          IF IsExtension(xt, T) THEN ORG.TypeTest(x, T, TRUE, guard); x.type := T
          ELSE ORS.Mark("not an extension")
          END
        ELSE ORS.Mark("incompatible types")
        END
      ELSIF ~guard THEN
        IF x.type.form = ORB.Pointer THEN
          ORG.TypeTest(x, T.base, FALSE, FALSE)
        ELSE
          ORG.MakeConstItem(x, ORB.boolType, 1)
        END
      ELSE
        x.obj := NIL
      END
    ELSE ORS.Mark("type mismatch")
    END ;
    IF ~guard THEN x.type := ORB.boolType END
  END TypeTest;

  PROCEDURE selector(VAR x: ORG.Item);
    VAR y: ORG.Item; obj: ORB.Object;
  BEGIN
    WHILE (sym = ORS.lbrak) OR (sym = ORS.period) OR (sym = ORS.arrow)
        OR (sym = ORS.lparen) & (x.type.form IN {ORB.Record, ORB.Pointer}) DO
      IF sym = ORS.lbrak THEN
        REPEAT ORS.Get(sym); expression(y);
          IF x.type.form = ORB.Array THEN
            CheckInt(y); ORG.Index(x, y); x.type := x.type.base
          ELSE ORS.Mark("not an array")
          END
        UNTIL sym # ORS.comma;
        Check(ORS.rbrak, "no ]")
      ELSIF sym = ORS.period THEN ORS.Get(sym);
        IF sym = ORS.ident THEN
          IF x.type.form = ORB.Pointer THEN ORG.DeRef(x); x.type := x.type.base END ;
          IF x.type.form = ORB.Record THEN
            obj := ORB.thisfield(x.type); ORS.Get(sym);
            IF obj # NIL THEN ORG.Field(x, obj); x.type := obj.type
            ELSE ORS.Mark("undef")
            END
          ELSE ORS.Mark("not a record")
          END
        ELSE ORS.Mark("ident?")
        END
      ELSIF sym = ORS.arrow THEN
        ORS.Get(sym);
        IF x.type.form = ORB.Pointer THEN ORG.DeRef(x); x.type := x.type.base
        ELSE ORS.Mark("not a pointer")
        END
      ELSIF (sym = ORS.lparen) & (x.type.form IN {ORB.Record, ORB.Pointer}) THEN (* type guard *)
        ORS.Get(sym);
        IF sym = ORS.ident THEN
          qualident(obj);
          IF obj.class = ORB.Typ THEN TypeTest(x, obj.type, TRUE)
          ELSE ORS.Mark("guard type expected")
          END
        ELSE ORS.Mark("not an identifier")
        END ;
        Check(ORS.rparen, ") missing")
      END
    END
  END selector;

  PROCEDURE EqualSignatures(t0, t1: ORB.Type): BOOLEAN;
    VAR p0, p1: ORB.Object; com: BOOLEAN; i: INTEGER;
  BEGIN com := TRUE;
    IF (t0.base = t1.base) & (t0.nofpar = t1.nofpar) THEN
      p0 := t0.dsc; p1 := t1.dsc; i := 0;
      WHILE (i < t0.nofpar) & (p0 # NIL) & (p1 # NIL) DO
        IF (p0.class = p1.class) & (p0.rdo = p1.rdo) &
          ((p0.type = p1.type) OR
          (p0.type.form = ORB.Array) & (p1.type.form = ORB.Array) &
          (p0.type.len = p1.type.len) & (p0.type.base = p1.type.base) OR
          (p0.type.form = ORB.Proc) & (p1.type.form = ORB.Proc) & EqualSignatures(p0.type, p1.type))
        THEN p0 := p0.next; p1 := p1.next; INC(i)
        ELSE p0 := NIL; com := FALSE
        END
      END
    ELSE com := FALSE
    END ;
    RETURN com
  END EqualSignatures;

  PROCEDURE CompTypes(t0, t1: ORB.Type; varpar: BOOLEAN): BOOLEAN;
  BEGIN (* check for assignment / parameter compatibility *)
    RETURN (t0 = t1)
      OR (t0.form = ORB.Array) & (t1.form = ORB.Array) & (t0.base = t1.base) & (t0.len = t1.len)
      OR (t0.form = ORB.Record) & (t1.form = ORB.Record) & IsExtension(t0, t1)
      OR ~varpar &
        ((t0.form = ORB.Pointer) & (t1.form = ORB.Pointer) & IsExtension(t0.base, t1.base)
        OR (t0.form = ORB.Proc) & (t1.form = ORB.Proc) & EqualSignatures(t0, t1)
        OR (t0.form IN {ORB.Pointer, ORB.Proc}) & (t1.form = ORB.NilTyp))
  END CompTypes;

  PROCEDURE Parameter(par: ORB.Object);
    VAR x: ORG.Item; varpar: BOOLEAN;
  BEGIN expression(x);
    IF par # NIL THEN
      varpar := par.class = ORB.Par;
      IF CompTypes(par.type, x.type, varpar) THEN
        IF ~varpar THEN ORG.ValueParam(x, par.type)
        ELSE
          IF ~par.rdo THEN CheckVar(x)
          ELSIF ~(x.mode IN {ORB.Var, ORB.Par, ORG.RegI}) THEN ORS.Mark("not a variable")
          END ;
          ORG.VarParam(x, par.type)
        END
      ELSIF (x.type.form = ORB.Array) & (par.type.form = ORB.Array) &
            (x.type.base = par.type.base) & (par.type.len < 0) THEN
        IF ~par.rdo THEN CheckVar(x)
        ELSIF ~(x.mode IN {ORB.Var, ORB.Par, ORG.RegI}) THEN ORS.Mark("not a variable")
        END ;
        ORG.OpenArrayParam(x)
      ELSIF (x.type.form = ORB.String) & varpar & par.rdo & (par.type.form = ORB.Array) &
            (par.type.base.form = ORB.Char) & (par.type.len < 0) THEN
        ORG.StringParam(x)
      ELSIF ~varpar & (par.type.form = ORB.Int) & (x.type.form = ORB.Int) THEN
        ORG.ValueParam(x, par.type) (* BYTE <-> INTEGER *)
      ELSIF (x.type.form = ORB.String) & (x.b = 2) & ~x.isHex & (par.class = ORB.Var) & (par.type.form = ORB.Char) THEN
        ORG.StrToChar(x); ORG.ValueParam(x, par.type)
      ELSIF (par.type.form = ORB.Array) & (par.type.base = ORB.byteType) &
            (par.type.len >= 0) & (par.type.size = x.type.size) THEN
        IF ~par.rdo THEN CheckVar(x)
        ELSIF ~(x.mode IN {ORB.Var, ORB.Par, ORG.RegI}) THEN ORS.Mark("not a variable")
        END ;
        ORG.VarParam(x, par.type)
      ELSE ORS.Mark("incompatible parameters")
      END
    END
  END Parameter;

  PROCEDURE ParamList(VAR x: ORG.Item);
    VAR n: INTEGER; par: ORB.Object;
  BEGIN par := x.type.dsc; n := 0;
    IF sym # ORS.rparen THEN
      Parameter(par); n := 1;
      WHILE sym = ORS.comma DO
        ORS.Get(sym);
        IF par # NIL THEN par := par.next END ;
        INC(n); Parameter(par)
      END ;
      Check(ORS.rparen, ") missing")
    ELSE ORS.Get(sym)
    END ;
    IF n < x.type.nofpar THEN ORS.Mark("too few params")
    ELSIF n > x.type.nofpar THEN ORS.Mark("too many params")
    END
  END ParamList;

  PROCEDURE StandFunc(VAR x: ORG.Item; fct: LONGINT; restyp: ORB.Type);
    VAR y: ORG.Item; n, npar: LONGINT;
  BEGIN Check(ORS.lparen, "no (");
    npar := fct MOD 10; fct := fct DIV 10; expression(x); n := 1;
    WHILE sym = ORS.comma DO ORS.Get(sym); expression(y); INC(n) END ;
    Check(ORS.rparen, "no )");
    IF n = npar THEN
      IF fct = 0 THEN (* ABS *)
        IF x.type.form IN {ORB.Int, ORB.Real} THEN ORG.Abs(x); restyp := x.type
        ELSE ORS.Mark("bad type")
        END
      ELSIF fct = 1 THEN (* ODD *) CheckInt(x); ORG.Odd(x)
      ELSIF fct = 2 THEN (* FLOOR *) CheckReal(x); ORG.Floor(x)
      ELSIF fct = 3 THEN (* FLT *) CheckInt(x); ORG.Float(x)
      ELSIF fct = 4 THEN (* ORD *)
        IF x.type.form IN {ORB.Char, ORB.Bool, ORB.Set} THEN ORG.Ord(x)
        ELSIF (x.type.form = ORB.String) & (x.b = 2) & ~x.isHex THEN ORG.StrToChar(x); ORG.Ord(x)
        ELSE ORS.Mark("bad type")
        END
      ELSIF fct = 5 THEN (* CHR *) CheckInt(x); ORG.Chr(x)
      ELSIF fct = 6 THEN (* LEN *)
        IF (x.type.form = ORB.Array) & (x.mode # ORB.Typ) THEN ORG.Len(x)
        ELSE ORS.Mark("not an array")
        END
      ELSIF fct IN {7, 8, 9} THEN (* LSL, ASR, ROR *) CheckInt(y);
        IF x.type.form IN {ORB.Int, ORB.Set} THEN
          ORG.Shift(fct - 7, x, y);
          IF x.type.form = ORB.Int THEN restyp := ORB.intType ELSE restyp := x.type END
        ELSE ORS.Mark("bad type")
        END
      ELSIF fct = 14 THEN (* SYSTEM.BIT *) CheckSysAddr(x); CheckInt(y); ORG.Bit(x, y)
      ELSIF fct = 16 THEN (* SYSTEM.VAL *)
        IF x.mode = ORB.Typ THEN
          IF (y.type.form = ORB.String) & (y.b = 2) & ~y.isHex THEN ORG.StrToChar(y) END ;
          restyp := x.type; ORG.SysVal(y, x.type); x := y
        ELSE ORS.Mark("casting not allowed")
        END
      ELSIF fct = 17 THEN (* SYSTEM.ADR *) ORG.Adr(x)
      ELSIF fct = 18 THEN (* SYSTEM.SIZE *)
        IF x.mode = ORB.Typ THEN ORG.MakeConstItem(x, ORB.intType, x.type.size)
        ELSE ORS.Mark("must be a type")
        END
      END ;
      x.type := restyp
    ELSE ORS.Mark("wrong nof params")
    END
  END StandFunc;

  PROCEDURE element(VAR x: ORG.Item);
    VAR y: ORG.Item;
  BEGIN expression(x); CheckSetVal(x);
    IF sym = ORS.upto THEN ORS.Get(sym); expression(y); CheckSetVal(y); ORG.Set(x, y)
    ELSE ORG.Singleton(x)
    END ;
    x.type := ORB.setType
  END element;

  PROCEDURE set(VAR x: ORG.Item);
    VAR y: ORG.Item;
  BEGIN
    IF sym >= ORS.if THEN
      IF sym # ORS.rbrace THEN ORS.Mark("} missing") END ;
      ORG.MakeConstItem(x, ORB.setType, 0)
    ELSE element(x);
      WHILE (sym = ORS.comma) OR (sym = ORS.plus) OR (sym = ORS.minus) OR
            ((sym >= ORS.char) & (sym <= ORS.ident)) DO
        IF sym = ORS.comma THEN ORS.Get(sym)
        ELSE ORS.Mark("missing comma")
        END ;
        element(y); ORG.SetOp(ORS.plus, x, y)
      END
    END
  END set;

  PROCEDURE factor(VAR x: ORG.Item);
    VAR obj: ORB.Object; rx: LONGINT;
  BEGIN (* sync *)
    IF (sym < ORS.char) OR (sym > ORS.ident) THEN ORS.Mark("expression expected");
      REPEAT ORS.Get(sym) UNTIL (sym >= ORS.char) & (sym <= ORS.for) OR (sym >= ORS.then)
    END ;
    IF sym = ORS.ident THEN
      qualident(obj);
      IF obj.class = ORB.SFunc THEN StandFunc(x, obj.val, obj.type)
      ELSE ORG.MakeItem(x, obj, level); selector(x);
        IF sym = ORS.lparen THEN
          ORS.Get(sym);
          IF (x.type.form = ORB.Proc) & (x.type.base.form # ORB.NoTyp) THEN
            ORG.PrepCall(x, rx); ParamList(x); ORG.Call(x, rx); x.type := x.type.base
          ELSE ORS.Mark("not a function"); ParamList(x)
          END
        END
      END
    ELSIF sym = ORS.int THEN ORG.MakeConstItem(x, ORB.intType, ORS.ival); ORS.Get(sym)
    ELSIF sym = ORS.real THEN ORG.MakeRealItem(x, ORS.rval); ORS.Get(sym)
    ELSIF sym = ORS.char THEN ORG.MakeConstItem(x, ORB.charType, ORS.ival); ORS.Get(sym)
    ELSIF sym = ORS.nil THEN ORS.Get(sym); ORG.MakeConstItem(x, ORB.nilType, 0)
    ELSIF sym = ORS.string THEN ORG.MakeStringItem(x, ORS.slen); ORS.Get(sym)
    ELSIF sym = ORS.lparen THEN ORS.Get(sym); expression(x); Check(ORS.rparen, "no )")
    ELSIF sym = ORS.lbrace THEN ORS.Get(sym); set(x); Check(ORS.rbrace, "no }")
    ELSIF sym = ORS.not THEN ORS.Get(sym); factor(x); CheckBool(x); ORG.Not(x)
    ELSIF sym = ORS.false THEN ORS.Get(sym); ORG.MakeConstItem(x, ORB.boolType, 0)
    ELSIF sym = ORS.true THEN ORS.Get(sym); ORG.MakeConstItem(x, ORB.boolType, 1)
    ELSE ORS.Mark("not a factor"); ORG.MakeConstItem(x, ORB.intType, 0)
    END
  END factor;

  PROCEDURE term(VAR x: ORG.Item);
    VAR y: ORG.Item; op, f: INTEGER;
  BEGIN factor(x); f := x.type.form;
    WHILE (sym >= ORS.times) & (sym <= ORS.and) DO
      op := sym; ORS.Get(sym);
      IF op = ORS.times THEN
        IF f = ORB.Int THEN factor(y); CheckInt(y); ORG.MulOp(x, y)
        ELSIF f = ORB.Real THEN factor(y); CheckReal(y); ORG.RealOp(op, x, y)
        ELSIF f = ORB.Set THEN factor(y); CheckSet(y); ORG.SetOp(op, x, y)
        ELSE ORS.Mark("bad type")
        END
      ELSIF (op = ORS.div) OR (op = ORS.mod) THEN
        CheckInt(x); factor(y); CheckInt(y); ORG.DivOp(op, x, y)
      ELSIF op = ORS.rdiv THEN
        IF f = ORB.Real THEN factor(y); CheckReal(y); ORG.RealOp(op, x, y)
        ELSIF f = ORB.Set THEN factor(y); CheckSet(y); ORG.SetOp(op, x, y)
        ELSE ORS.Mark("bad type")
        END
      ELSE (* op = and *) CheckBool(x); ORG.And1(x); factor(y); CheckBool(y); ORG.And2(x, y)
      END ;
      f := x.type.form
    END
  END term;

  PROCEDURE SimpleExpression(VAR x: ORG.Item);
    VAR y: ORG.Item; op: INTEGER;
  BEGIN
    IF sym = ORS.minus THEN ORS.Get(sym); term(x);
      IF x.type.form IN {ORB.Int, ORB.Real, ORB.Set} THEN ORG.Neg(x) ELSE CheckInt(x) END
    ELSIF sym = ORS.plus THEN ORS.Get(sym); term(x);
      IF ~(x.type.form IN {ORB.Int, ORB.Real, ORB.Set}) THEN CheckInt(x) END
    ELSE term(x)
    END ;
    WHILE (sym >= ORS.plus) & (sym <= ORS.or) DO
      op := sym; ORS.Get(sym);
      IF op = ORS.or THEN CheckBool(x); ORG.Or1(x); term(y); CheckBool(y); ORG.Or2(x, y)
      ELSIF x.type.form = ORB.Addr THEN term(y); CheckIntOrAddr(y); ORG.AddOp(op, x, y)
      ELSIF x.type.form = ORB.Int THEN term(y); CheckIntOrAddr(y); ORG.AddOp(op, x, y)
      ELSIF x.type.form = ORB.Real THEN term(y); CheckReal(y); ORG.RealOp(op, x, y)
      ELSE CheckSet(x); term(y); CheckSet(y); ORG.SetOp(op, x, y)
      END
    END
  END SimpleExpression;

  PROCEDURE expression0(VAR x: ORG.Item);
    VAR y: ORG.Item; obj: ORB.Object; rel, xf, yf: INTEGER;
  BEGIN SimpleExpression(x);
    IF (sym >= ORS.eql) & (sym <= ORS.geq) THEN
      rel := sym; ORS.Get(sym); SimpleExpression(y); xf := x.type.form; yf := y.type.form;
      IF x.type = y.type THEN
        IF xf IN {ORB.Char, ORB.Int, ORB.Addr} THEN ORG.IntRelation(rel, x, y)
        ELSIF xf = ORB.Real THEN ORG.RealRelation(rel, x, y)
        ELSIF xf IN {ORB.Set, ORB.Pointer, ORB.Proc, ORB.NilTyp, ORB.Bool} THEN
          IF rel <= ORS.neq THEN ORG.IntRelation(rel, x, y) ELSE ORS.Mark("only = or #") END
        ELSIF (xf = ORB.Array) & (x.type.base.form = ORB.Char) OR (xf = ORB.String) THEN
          ORG.StringRelation(rel, x, y)
        ELSE ORS.Mark("illegal comparison")
        END
      ELSIF (xf IN {ORB.Pointer, ORB.Proc}) & (yf = ORB.NilTyp)
          OR (yf IN {ORB.Pointer, ORB.Proc}) & (xf = ORB.NilTyp) THEN
        IF rel <= ORS.neq THEN ORG.IntRelation(rel, x, y) ELSE ORS.Mark("only = or #") END
      ELSIF (xf = ORB.Pointer) & (yf = ORB.Pointer) &
          (IsExtension(x.type.base, y.type.base) OR IsExtension(y.type.base, x.type.base))
          OR (xf = ORB.Proc) & (yf = ORB.Proc) & EqualSignatures(x.type, y.type) THEN
        IF rel <= ORS.neq THEN ORG.IntRelation(rel, x, y) ELSE ORS.Mark("only = or #") END
      ELSIF (xf = ORB.Array) & (x.type.base.form = ORB.Char) &
            ((yf = ORB.String) OR (yf = ORB.Array) & (y.type.base.form = ORB.Char))
          OR (yf = ORB.Array) & (y.type.base.form = ORB.Char) & (xf = ORB.String) THEN
        ORG.StringRelation(rel, x, y)
      ELSIF (xf = ORB.Char) & (yf = ORB.String) & (y.b = 2) & ~y.isHex THEN
        ORG.StrToChar(y); ORG.IntRelation(rel, x, y)
      ELSIF (yf = ORB.Char) & (xf = ORB.String) & (x.b = 2) & ~x.isHex THEN
        ORG.StrToChar(x); ORG.IntRelation(rel, x, y)
      ELSIF (xf = ORB.Int) & (yf = ORB.Int) THEN ORG.IntRelation(rel, x, y) (* BYTE *)
      ELSE ORS.Mark("illegal comparison")
      END ;
      x.type := ORB.boolType
    ELSIF sym = ORS.in THEN
      ORS.Get(sym); CheckInt(x); SimpleExpression(y); CheckSet(y); ORG.In(x, y);
      x.type := ORB.boolType
    ELSIF sym = ORS.is THEN
      ORS.Get(sym);
      IF sym = ORS.ident THEN
        qualident(obj);
        IF obj.class = ORB.Typ THEN TypeTest(x, obj.type, FALSE)
        ELSE ORS.Mark("type expected")
        END
      ELSE ORS.Mark("identifier expected")
      END ;
      x.type := ORB.boolType
    END
  END expression0;

  (* ---- Statements ---- *)

  PROCEDURE StandProc(pno: LONGINT);
    VAR nap, npar: LONGINT;
      x, y, z: ORG.Item;
  BEGIN Check(ORS.lparen, "no (");
    npar := pno MOD 10; pno := pno DIV 10; expression(x); nap := 1;
    IF sym = ORS.comma THEN
      ORS.Get(sym); expression(y); nap := 2; z.type := ORB.noType;
      WHILE sym = ORS.comma DO ORS.Get(sym); expression(z); INC(nap) END
    ELSE y.type := ORB.noType
    END ;
    Check(ORS.rparen, "no )");
    IF (npar = nap) OR ((pno IN {0, 1}) & (nap = 2)) THEN
      IF pno IN {0, 1} THEN (* INC, DEC *)
        CheckInt(x); CheckVar(x);
        IF y.type # ORB.noType THEN CheckInt(y) END ;
        ORG.Increment(pno, x, y)
      ELSIF pno IN {2, 3} THEN (* INCL, EXCL *)
        CheckSet(x); CheckVar(x); CheckInt(y); ORG.Include(pno - 2, x, y)
      ELSIF pno = 4 THEN CheckBool(x); ORG.Assert(x)
      ELSIF pno = 5 THEN (* NEW *) CheckVar(x);
        IF (x.type.form = ORB.Pointer) & (x.type.base.form = ORB.Record) THEN ORG.New(x)
        ELSE ORS.Mark("not a pointer to record")
        END
      ELSIF pno = 6 THEN CheckReal(x); CheckInt(y); CheckVar(x); ORG.Pack(x, y)
      ELSIF pno = 7 THEN
        CheckReal(x); CheckVar(x);
        IF y.type # ORB.intType THEN ORS.Mark("not Integer"); y.type := ORB.intType END ;
        CheckVar(y); ORG.Unpk(x, y)
      ELSIF pno = 10 THEN
        CheckSysAddr(x); CheckVar(y);
        IF y.type.form IN {ORB.Byte .. ORB.Pointer, ORB.Proc, ORB.Addr} THEN ORG.Get(x, y)
        ELSE ORS.Mark("bad type")
        END
      ELSIF pno = 11 THEN
        CheckSysAddr(x);
        IF (y.type.form = ORB.String) & (y.b = 2) & ~y.isHex THEN ORG.StrToChar(y) END ;
        IF y.type.form IN {ORB.Byte .. ORB.Pointer, ORB.Proc, ORB.Addr} THEN ORG.Put(x, y)
        ELSE ORS.Mark("bad type")
        END
      ELSIF pno = 12 THEN CheckSysAddr(x); CheckSysAddr(y); CheckInt(z); ORG.Copy(x, y, z)
      END
    ELSE ORS.Mark("wrong nof parameters")
    END
  END StandProc;

  PROCEDURE StatSequence;
    VAR obj: ORB.Object;
      orgtype: ORB.Type;
      x, y, z, w: ORG.Item;
      rx, hiSlot, caseReg, extR: LONGINT;
      thenLbl, elseLbl, endLbl, loopLbl, dispLbl: INTEGER;
      caseTab: ARRAY ORG.MaxCases OF ORG.CaseRange;
      nCases: INTEGER;
      prevRdo, saved: BOOLEAN;

    PROCEDURE TypeCase(obj: ORB.Object; endLbl: INTEGER);
      VAR typobj: ORB.Object; cx: ORG.Item;
        bodyLbl, nextLbl: INTEGER;
    BEGIN
      IF sym = ORS.ident THEN
        qualident(typobj); ORG.MakeItem(cx, obj, level);
        IF typobj.class # ORB.Typ THEN ORS.Mark("not a type") END ;
        TypeTest(cx, typobj.type, FALSE);
        bodyLbl := ORL.NewLabel(); nextLbl := ORL.NewLabel();
        ORG.CondBranch(cx, bodyLbl, nextLbl);
        ORG.PlaceLabel(bodyLbl);
        obj.type := typobj.type;
        Check(ORS.colon, ": expected");
        StatSequence;
        ORG.EmitJump(endLbl);
        ORG.PlaceLabel(nextLbl)
      ELSIF (sym # ORS.bar) & (sym # ORS.end) THEN
        ORS.Mark("type id expected")
      END
    END TypeCase;

    PROCEDURE CaseLabel(caseForm: INTEGER; VAR val: LONGINT);
      VAR cx: ORG.Item; saved: BOOLEAN;
    BEGIN
      ORG.SetConstMode(TRUE, saved);
      expression(cx);
      ORG.SetConstMode(FALSE, saved);
      IF (cx.type.form = ORB.String) & (cx.b = 2) & ~cx.isHex THEN ORG.StrToChar(cx) END ;
      IF cx.mode # ORB.Const THEN ORS.Mark("constant expected"); val := 0
      ELSIF (caseForm = ORB.Int) & (cx.type.form = ORB.Int) THEN val := cx.a
      ELSIF (caseForm = ORB.Char) & (cx.type.form = ORB.Char) THEN val := cx.a
      ELSE ORS.Mark("case label type mismatch"); val := 0
      END
    END CaseLabel;

    PROCEDURE NumericCaseArm(caseForm, endLbl: INTEGER;
                             VAR caseTab: ARRAY OF ORG.CaseRange;
                             VAR nCases: INTEGER);
      VAR lo, hi: LONGINT;
        armLbl, i: INTEGER;
        dup, more: BOOLEAN;
    BEGIN
      IF (sym # ORS.bar) & (sym # ORS.else) & (sym # ORS.end) THEN
        armLbl := ORL.NewLabel();
        REPEAT
          CaseLabel(caseForm, lo);
          IF sym = ORS.upto THEN ORS.Get(sym); CaseLabel(caseForm, hi)
          ELSE hi := lo
          END ;
          IF hi < lo THEN
            ORS.Mark("invalid case range")
          ELSE
            dup := FALSE; i := 0;
            WHILE (~dup) & (i < nCases) DO
              IF (lo <= caseTab[i].hi) & (hi >= caseTab[i].lo) THEN dup := TRUE END ;
              INC(i)
            END ;
            IF dup THEN
              ORS.Mark("duplicate case label")
            ELSIF nCases < ORG.MaxCases THEN
              caseTab[nCases].lo := lo; caseTab[nCases].hi := hi;
              caseTab[nCases].lbl := armLbl; INC(nCases)
            ELSE ORS.Mark("too many case labels")
            END
          END ;
          IF sym = ORS.comma THEN
            ORS.Get(sym);
            IF sym = ORS.colon THEN ORS.Mark("case label expected"); more := FALSE
            ELSE more := TRUE
            END
          ELSIF (sym = ORS.plus) OR (sym = ORS.minus) OR
                ((sym >= ORS.char) & (sym <= ORS.ident)) THEN
            ORS.Mark("comma expected"); more := TRUE
          ELSE more := FALSE
          END
        UNTIL ~more;
        Check(ORS.colon, ": expected");
        ORG.PlaceLabel(armLbl);
        StatSequence;
        ORG.EmitJump(endLbl)
      END
    END NumericCaseArm;

  BEGIN (* StatSequence *)
    REPEAT (* sync *) obj := NIL;
      IF ~((sym >= ORS.ident) & (sym <= ORS.for) OR (sym >= ORS.semicolon)) THEN
        ORS.Mark("statement expected");
        REPEAT ORS.Get(sym) UNTIL (sym >= ORS.ident)
      END ;
      IF sym = ORS.ident THEN
        qualident(obj); ORG.MakeItem(x, obj, level);
        IF x.mode = ORB.SProc THEN StandProc(obj.val)
        ELSE selector(x);
          IF sym = ORS.becomes THEN (* assignment *)
            ORS.Get(sym); CheckVar(x); expression(y);
            IF CompTypes(x.type, y.type, FALSE) THEN
              IF (x.type.form <= ORB.Pointer) OR (x.type.form = ORB.Proc) OR (x.type.form = ORB.Addr) THEN
                ORG.Store(x, y)
              ELSE ORG.StoreStruct(x, y)
              END
            ELSIF (x.type.form = ORB.Array) & (y.type.form = ORB.Array) &
                  (x.type.base = y.type.base) & (y.type.len < 0) THEN
              ORG.StoreStruct(x, y)
            ELSIF (x.type.form = ORB.Array) & (x.type.base.form = ORB.Char) & (y.type.form = ORB.String) THEN
              ORG.CopyString(x, y)
            ELSIF (x.type.form = ORB.Int) & (y.type.form = ORB.Int) THEN
              ORG.Store(x, y) (* BYTE *)
            ELSIF (x.type.form = ORB.Char) & (y.type.form = ORB.String) & (y.b = 2) & ~y.isHex THEN
              ORG.StrToChar(y); ORG.Store(x, y)
            ELSE ORS.Mark("illegal assignment")
            END
          ELSIF sym = ORS.eql THEN ORS.Mark("should be :="); ORS.Get(sym); expression(y)
          ELSIF sym = ORS.lparen THEN (* procedure call *)
            ORS.Get(sym);
            IF (x.type.form = ORB.Proc) & (x.type.base.form = ORB.NoTyp) THEN
              ORG.PrepCall(x, rx); ParamList(x); ORG.Call(x, rx)
            ELSE ORS.Mark("not a procedure"); ParamList(x)
            END
          ELSIF x.type.form = ORB.Proc THEN (* procedure call without parameters *)
            IF x.type.nofpar > 0 THEN ORS.Mark("missing parameters") END ;
            IF x.type.base.form = ORB.NoTyp THEN ORG.PrepCall(x, rx); ORG.Call(x, rx)
            ELSE ORS.Mark("not a procedure")
            END
          ELSIF x.mode = ORB.Typ THEN ORS.Mark("illegal assignment")
          ELSE ORS.Mark("not a procedure")
          END
        END
      ELSIF sym = ORS.if THEN
        ORS.Get(sym); endLbl := ORL.NewLabel();
        expression(x); CheckBool(x);
        thenLbl := ORL.NewLabel(); elseLbl := ORL.NewLabel();
        ORG.CondBranch(x, thenLbl, elseLbl);
        Check(ORS.then, "no THEN");
        ORG.PlaceLabel(thenLbl); StatSequence; ORG.EmitJump(endLbl);
        WHILE sym = ORS.elsif DO
          ORS.Get(sym); ORG.PlaceLabel(elseLbl);
          expression(x); CheckBool(x);
          thenLbl := ORL.NewLabel(); elseLbl := ORL.NewLabel();
          ORG.CondBranch(x, thenLbl, elseLbl);
          Check(ORS.then, "no THEN");
          ORG.PlaceLabel(thenLbl); StatSequence; ORG.EmitJump(endLbl)
        END ;
        ORG.PlaceLabel(elseLbl);
        IF sym = ORS.else THEN ORS.Get(sym); StatSequence END ;
        ORG.PlaceLabel(endLbl);
        Check(ORS.end, "no END")
      ELSIF sym = ORS.while THEN
        ORS.Get(sym);
        loopLbl := ORL.NewLabel(); ORG.PlaceLabel(loopLbl);
        expression(x); CheckBool(x);
        thenLbl := ORL.NewLabel(); elseLbl := ORL.NewLabel();
        ORG.CondBranch(x, thenLbl, elseLbl);
        Check(ORS.do, "no DO");
        ORG.PlaceLabel(thenLbl); StatSequence; ORG.EmitJump(loopLbl);
        WHILE sym = ORS.elsif DO
          ORS.Get(sym); ORG.PlaceLabel(elseLbl);
          expression(x); CheckBool(x);
          thenLbl := ORL.NewLabel(); elseLbl := ORL.NewLabel();
          ORG.CondBranch(x, thenLbl, elseLbl);
          Check(ORS.do, "no DO");
          ORG.PlaceLabel(thenLbl); StatSequence; ORG.EmitJump(loopLbl)
        END ;
        ORG.PlaceLabel(elseLbl);
        Check(ORS.end, "no END")
      ELSIF sym = ORS.repeat THEN
        ORS.Get(sym);
        loopLbl := ORL.NewLabel(); endLbl := ORL.NewLabel();
        ORG.PlaceLabel(loopLbl); StatSequence;
        IF sym = ORS.until THEN
          ORS.Get(sym); expression(x); CheckBool(x);
          ORG.CondBranch(x, endLbl, loopLbl);
          ORG.PlaceLabel(endLbl)
        ELSE ORS.Mark("missing UNTIL")
        END
      ELSIF sym = ORS.for THEN
        ORS.Get(sym);
        IF sym = ORS.ident THEN
          qualident(obj); ORG.MakeItem(x, obj, level); CheckInt(x); CheckVar(x);
          IF sym = ORS.becomes THEN
            ORS.Get(sym); expression(y); CheckInt(y);
            IF y.mode IN {ORB.Var, ORB.Par, ORG.RegI} THEN rx := ORG.LoadVal(y) END ;
            Check(ORS.to, "no TO"); expression(z); CheckInt(z);
            prevRdo := obj.rdo; obj.rdo := TRUE;
            IF sym = ORS.by THEN
              ORS.Get(sym);
              ORG.SetConstMode(TRUE, saved);
              expression(w);
              ORG.SetConstMode(FALSE, saved);
              CheckConst(w); CheckInt(w)
            ELSE ORG.MakeConstItem(w, ORB.intType, 1)
            END ;
            Check(ORS.do, "no DO");
            ORG.ForInit(x, y, z, w.a, hiSlot, loopLbl, endLbl);
            StatSequence;
            Check(ORS.end, "no END");
            ORG.ForStep(x, w.a, hiSlot, loopLbl, endLbl);
            obj.rdo := prevRdo
          ELSE ORS.Mark(":= expected")
          END
        ELSE ORS.Mark("identifier expected")
        END
      ELSIF sym = ORS.case THEN
        ORS.Get(sym);
        expression(x);
        IF (x.obj # NIL) & (x.mode IN {ORB.Var, ORB.Par}) &
            ((x.type.form = ORB.Pointer) OR
            (x.type.form = ORB.Record) & (x.mode = ORB.Par)) THEN
          (* Type CASE *)
          obj := x.obj; orgtype := obj.type;
          endLbl := ORL.NewLabel();
          Check(ORS.of, "OF expected");
          TypeCase(obj, endLbl);
          WHILE sym = ORS.bar DO
            ORS.Get(sym); obj.type := orgtype; TypeCase(obj, endLbl)
          END ;
          obj.type := orgtype;
          ORG.PlaceLabel(endLbl)
        ELSIF x.type.form IN {ORB.Int, ORB.Char} THEN
          (* Numeric / Char CASE -> native PIR switch.i32 *)
          caseReg := ORG.LoadVal(x);
          IF x.type.form = ORB.Char THEN
            extR := ORL.NewReg();
            ORL.EStr("    "); ORL.EReg(extR); ORL.EStr(" = zext.i32 ");
            ORL.EReg(caseReg); ORL.ELn;
            caseReg := extR
          END ;
          dispLbl := ORL.NewLabel();
          elseLbl := ORL.NewLabel();
          endLbl := ORL.NewLabel();
          ORG.EmitJump(dispLbl);
          nCases := 0;
          Check(ORS.of, "OF expected");
          NumericCaseArm(x.type.form, endLbl, caseTab, nCases);
          WHILE sym = ORS.bar DO
            ORS.Get(sym); NumericCaseArm(x.type.form, endLbl, caseTab, nCases)
          END ;
          ORG.PlaceLabel(elseLbl);
          IF sym = ORS.else THEN
            ORS.Get(sym); StatSequence;
            ORG.EmitJump(endLbl)
          ELSE
            ORG.EmitTrap(6)
          END ;
          ORG.PlaceLabel(dispLbl);
          ORG.EmitSwitch(caseReg, nCases, caseTab, elseLbl);
          ORG.PlaceLabel(endLbl)
        ELSE ORS.Mark("invalid case expression")
        END ;
        Check(ORS.end, "no END")
      END ;
      IF sym = ORS.semicolon THEN ORS.Get(sym)
      ELSIF sym < ORS.semicolon THEN ORS.Mark("missing semicolon?")
      END
    UNTIL sym > ORS.semicolon
  END StatSequence;

  (* ---- Types and Declarations ---- *)

  PROCEDURE IdentList(class: INTEGER; VAR first: ORB.Object);
    VAR obj: ORB.Object;
  BEGIN
    IF sym = ORS.ident THEN
      ORB.NewObj(first, ORS.id, class); ORS.Get(sym); CheckExport(first.expo);
      WHILE sym = ORS.comma DO
        ORS.Get(sym);
        IF sym = ORS.ident THEN ORB.NewObj(obj, ORS.id, class); ORS.Get(sym); CheckExport(obj.expo)
        ELSE ORS.Mark("ident?")
        END
      END ;
      IF sym = ORS.colon THEN ORS.Get(sym) ELSE ORS.Mark(":?") END
    ELSE first := NIL
    END
  END IdentList;

  PROCEDURE ArrayType(VAR type: ORB.Type);
    VAR x: ORG.Item; typ: ORB.Type; len: LONGINT;
  BEGIN NEW(typ); typ.form := ORB.NoTyp; typ.mno := 0;
    expression(x);
    IF (x.mode = ORB.Const) & (x.type.form = ORB.Int) & (x.a >= 0) THEN len := x.a
    ELSE len := 1; ORS.Mark("not a valid length")
    END ;
    IF sym = ORS.of THEN ORS.Get(sym); Type(typ.base);
      IF (typ.base.form = ORB.Array) & (typ.base.len < 0) THEN ORS.Mark("dyn array not allowed") END
    ELSIF sym = ORS.comma THEN ORS.Get(sym); ArrayType(typ.base)
    ELSE ORS.Mark("missing OF"); typ.base := ORB.intType
    END ;
    typ.align := ORB.TypeAlign(typ.base);
    IF (len > 0) & (typ.base.size > 0) & (len > 2147483647 DIV typ.base.size) THEN
      ORS.Mark("size overflow"); typ.size := 0
    ELSE
      typ.size := len * typ.base.size
    END ;
    typ.form := ORB.Array; typ.len := len; type := typ
  END ArrayType;

  PROCEDURE RecordType(VAR type: ORB.Type);
    VAR obj, obj0, new, bot, base: ORB.Object;
      typ, tp: ORB.Type;
      offset, off, n, al, recAlign: LONGINT;
  BEGIN NEW(typ); typ.form := ORB.NoTyp; typ.base := NIL; typ.mno := 0; typ.len := 0;
    typ.nofpar := 0; offset := 0; recAlign := 1; bot := NIL;
    IF sym = ORS.lparen THEN
      ORS.Get(sym); (* record extension *)
      IF level # 0 THEN ORS.Mark("extension of local types not implemented") END ;
      IF sym = ORS.ident THEN
        qualident(base);
        IF base.class = ORB.Typ THEN
          IF base.type.form = ORB.Record THEN
            typ.base := base.type;
            typ.nofpar := typ.base.nofpar + 1;
            bot := typ.base.dsc; offset := typ.base.size;
            recAlign := ORB.TypeAlign(typ.base)
          ELSE ORS.Mark("invalid extension")
          END
        ELSE ORS.Mark("type expected")
        END
      ELSE ORS.Mark("ident expected")
      END ;
      Check(ORS.rparen, "no )")
    END ;
    WHILE sym = ORS.ident DO  (* fields *)
      n := 0; obj := bot;
      WHILE sym = ORS.ident DO
        obj0 := obj;
        WHILE (obj0 # NIL) & (obj0.name # ORS.id) DO obj0 := obj0.next END ;
        IF obj0 # NIL THEN ORS.Mark("mult def") END ;
        NEW(new); ORS.CopyId(new.name); new.class := ORB.Fld;
        new.next := obj; new.rdo := FALSE; obj := new; INC(n);
        ORS.Get(sym); CheckExport(new.expo);
        IF (sym # ORS.comma) & (sym # ORS.colon) THEN ORS.Mark("comma expected")
        ELSIF sym = ORS.comma THEN ORS.Get(sym)
        END
      END ;
      Check(ORS.colon, "colon expected"); Type(tp);
      IF (tp.form = ORB.Array) & (tp.len < 0) THEN ORS.Mark("dyn array not allowed") END ;
      al := ORB.TypeAlign(tp);
      IF al > recAlign THEN recAlign := al END ;
      IF (al > 1) & (offset > 2147483647 - al + 1) THEN
        ORS.Mark("size overflow")
      ELSE
        offset := ORB.AlignUp(offset, al)
      END ;
      IF (tp.size > 0) & (n > (2147483647 - offset) DIV tp.size) THEN
        ORS.Mark("size overflow");
        obj0 := obj;
        WHILE obj0 # bot DO
          obj0.type := tp; obj0.lev := 0; obj0.val := 0; obj0 := obj0.next
        END
      ELSE
        offset := offset + n * tp.size; off := offset; obj0 := obj;
        WHILE obj0 # bot DO
          obj0.type := tp; obj0.lev := 0; off := off - tp.size;
          obj0.val := off; obj0 := obj0.next
        END
      END ;
      bot := obj;
      IF sym = ORS.semicolon THEN ORS.Get(sym)
      ELSIF sym # ORS.end THEN ORS.Mark("; or END")
      END
    END ;
    typ.form := ORB.Record; typ.dsc := bot;
    typ.align := recAlign;
    IF (recAlign > 1) & (offset > 2147483647 - recAlign + 1) THEN
      ORS.Mark("size overflow"); typ.size := 0
    ELSE
      typ.size := ORB.AlignUp(offset, recAlign)
    END ;
    IF typ.len = 0 THEN ORG.BuildTD(typ, dc) END ;
    type := typ
  END RecordType;

  PROCEDURE FPSection(VAR adr: LONGINT; VAR nofpar: INTEGER);
    VAR obj, first: ORB.Object; tp: ORB.Type;
      al: LONGINT; cl: INTEGER; rdo: BOOLEAN;
  BEGIN
    IF sym = ORS.var THEN ORS.Get(sym); cl := ORB.Par ELSE cl := ORB.Var END ;
    IdentList(cl, first); FormalType(tp, 0); rdo := FALSE;
    IF (cl = ORB.Var) & ((tp.form = ORB.Array) OR (tp.form = ORB.Record)) THEN cl := ORB.Par; rdo := TRUE END ;
    obj := first;
    WHILE obj # NIL DO
      INC(nofpar); obj.class := cl; obj.type := tp; obj.rdo := rdo; obj.lev := level;
      IF (tp.form = ORB.Array) & (tp.len < 0) THEN
        adr := ORB.AlignUp(adr, ORB.PtrSize);
        obj.val := adr;
        adr := ORB.AlignUp(adr + ORB.PtrSize, 4) + 4
      ELSIF tp.form = ORB.Record THEN
        adr := ORB.AlignUp(adr, ORB.PtrSize);
        obj.val := adr;
        adr := adr + 2 * ORB.PtrSize
      ELSIF (cl = ORB.Par) OR (tp.form = ORB.Array) THEN
        adr := ORB.AlignUp(adr, ORB.PtrSize);
        obj.val := adr;
        adr := adr + ORB.PtrSize
      ELSE
        al := ORB.TypeAlign(tp);
        adr := ORB.AlignUp(adr, al);
        obj.val := adr;
        adr := adr + tp.size
      END ;
      obj := obj.next
    END
  END FPSection;

  PROCEDURE ProcedureType(ptype: ORB.Type; VAR parblksize: LONGINT);
    VAR obj: ORB.Object; size: LONGINT; nofpar: INTEGER;
  BEGIN ptype.base := ORB.noType; size := parblksize; nofpar := 0; ptype.dsc := NIL;
    IF sym = ORS.lparen THEN
      ORS.Get(sym);
      IF sym = ORS.rparen THEN ORS.Get(sym)
      ELSE FPSection(size, nofpar);
        WHILE sym = ORS.semicolon DO ORS.Get(sym); FPSection(size, nofpar) END ;
        Check(ORS.rparen, "no )")
      END ;
      IF sym = ORS.colon THEN  (* function *)
        ORS.Get(sym);
        IF sym = ORS.ident THEN
          qualident(obj); ptype.base := obj.type;
          IF ~((obj.class = ORB.Typ) &
               ((obj.type.form IN {ORB.Byte .. ORB.Pointer, ORB.Proc}) OR (obj.type.form = ORB.Addr))) THEN
            ORS.Mark("illegal function type")
          END
        ELSE ORS.Mark("type identifier expected")
        END
      END
    END ;
    ptype.nofpar := nofpar; parblksize := size
  END ProcedureType;

  PROCEDURE FormalType0(VAR typ: ORB.Type; dim: INTEGER);
    VAR obj: ORB.Object; dmy: LONGINT;
  BEGIN
    IF sym = ORS.ident THEN
      qualident(obj);
      IF obj.class = ORB.Typ THEN typ := obj.type
      ELSE ORS.Mark("not a type"); typ := ORB.intType
      END
    ELSIF sym = ORS.array THEN
      ORS.Get(sym); Check(ORS.of, "OF ?");
      IF dim >= 1 THEN ORS.Mark("multi-dimensional open arrays not implemented") END ;
      NEW(typ); typ.form := ORB.Array; typ.len := -1;
      typ.size := ORB.PtrSize + 4; typ.align := ORB.PtrSize; typ.mno := 0;
      FormalType(typ.base, dim + 1)
    ELSIF sym = ORS.procedure THEN
      ORS.Get(sym); ORB.OpenScope;
      NEW(typ); typ.form := ORB.Proc; typ.size := ORB.PtrSize; typ.align := ORB.PtrSize;
      typ.mno := 0; dmy := 0; ProcedureType(typ, dmy);
      typ.dsc := ORB.topScope.next; ORB.CloseScope
    ELSE ORS.Mark("identifier expected"); typ := ORB.noType
    END
  END FormalType0;

  PROCEDURE CheckRecLevel(lev: INTEGER);
  BEGIN
    IF lev # 0 THEN ORS.Mark("ptr base must be global") END
  END CheckRecLevel;

  PROCEDURE Type0(VAR type: ORB.Type);
    VAR dmy: LONGINT; obj: ORB.Object; ptbase: PtrBase;
  BEGIN type := ORB.intType; (* sync *)
    IF (sym # ORS.ident) & (sym < ORS.array) THEN ORS.Mark("not a type");
      REPEAT ORS.Get(sym) UNTIL (sym = ORS.ident) OR (sym >= ORS.array)
    END ;
    IF sym = ORS.ident THEN
      qualident(obj);
      IF obj.class = ORB.Typ THEN
        IF (obj.type # NIL) & (obj.type.form # ORB.NoTyp) THEN type := obj.type END
      ELSE ORS.Mark("not a type or undefined")
      END
    ELSIF sym = ORS.array THEN ORS.Get(sym); ArrayType(type)
    ELSIF sym = ORS.record THEN
      ORS.Get(sym); RecordType(type); Check(ORS.end, "no END")
    ELSIF sym = ORS.pointer THEN
      ORS.Get(sym); Check(ORS.to, "no TO");
      NEW(type); type.form := ORB.Pointer; type.size := ORB.PtrSize; type.align := ORB.PtrSize;
      type.mno := 0; type.base := ORB.intType;
      IF sym = ORS.ident THEN
        obj := ORB.thisObj();
        IF obj # NIL THEN
          IF obj.class = ORB.Mod THEN
            qualident(obj);
            IF (obj.class = ORB.Typ) & (obj.type.form = ORB.Record) THEN
              type.base := obj.type
            ELSE ORS.Mark("no valid base type")
            END
          ELSE
            IF (obj.class = ORB.Typ) & (obj.type.form IN {ORB.Record, ORB.NoTyp}) THEN
              CheckRecLevel(obj.lev); type.base := obj.type
            ELSE ORS.Mark("no valid base type")
            END ;
            ORS.Get(sym)
          END
        ELSE CheckRecLevel(level);
          NEW(ptbase); ORS.CopyId(ptbase.name); ptbase.type := type;
          ptbase.next := pbsList; pbsList := ptbase;
          ORS.Get(sym)
        END
      ELSE Type(type.base);
        IF type.base.form # ORB.Record THEN ORS.Mark("must point to record") END ;
        CheckRecLevel(level)
      END
    ELSIF sym = ORS.procedure THEN
      ORS.Get(sym); ORB.OpenScope;
      NEW(type); type.form := ORB.Proc; type.size := ORB.PtrSize; type.align := ORB.PtrSize;
      type.mno := 0; dmy := 0;
      ProcedureType(type, dmy); type.dsc := ORB.topScope.next; ORB.CloseScope
    ELSE ORS.Mark("illegal type")
    END
  END Type0;

  PROCEDURE Declarations(VAR varsize: LONGINT);
    VAR obj, first: ORB.Object;
      x: ORG.Item; tp: ORB.Type; ptbase: PtrBase;
      expo: BOOLEAN; id: ORS.Ident;
      al: LONGINT;
  BEGIN (* sync *) pbsList := NIL;
    IF (sym < ORS.const) & (sym # ORS.end) & (sym # ORS.return) THEN ORS.Mark("declaration?");
      REPEAT ORS.Get(sym) UNTIL (sym >= ORS.const) OR (sym = ORS.end) OR (sym = ORS.return)
    END ;
    IF sym = ORS.const THEN
      ORS.Get(sym);
      WHILE sym = ORS.ident DO
        ORS.CopyId(id); ORS.Get(sym); CheckExport(expo);
        IF sym = ORS.eql THEN ORS.Get(sym) ELSE ORS.Mark("= ?") END ;
        expression(x);
        IF (x.type.form = ORB.String) & (x.b = 2) & ~x.isHex THEN ORG.StrToChar(x) END ;
        ORB.NewObj(obj, id, ORB.Const); obj.expo := expo;
        IF (x.mode = ORB.Const) & (x.type.form # ORB.Proc) THEN
          obj.val := x.a; obj.lev := x.b; obj.type := x.type;
          IF x.type.form = ORB.String THEN obj.exno := x.strIdx END
        ELSE ORS.Mark("expression not constant"); obj.type := ORB.intType
        END ;
        Check(ORS.semicolon, "; missing")
      END
    END ;
    IF sym = ORS.type THEN
      ORS.Get(sym);
      WHILE sym = ORS.ident DO
        ORS.CopyId(id); ORS.Get(sym); CheckExport(expo);
        IF sym = ORS.eql THEN ORS.Get(sym) ELSE ORS.Mark("=?") END ;
        Type(tp);
        ORB.NewObj(obj, id, ORB.Typ); obj.type := tp; obj.expo := expo; obj.lev := level;
        IF tp.typobj = NIL THEN tp.typobj := obj END ;
        IF expo & (obj.type.form = ORB.Record) THEN obj.exno := exno; INC(exno) ELSE obj.exno := 0 END ;
        IF tp.form = ORB.Record THEN
          ptbase := pbsList;
          WHILE ptbase # NIL DO
            IF obj.name = ptbase.name THEN ptbase.type.base := obj.type END ;
            ptbase := ptbase.next
          END
        END ;
        Check(ORS.semicolon, "; missing")
      END
    END ;
    IF sym = ORS.var THEN
      ORS.Get(sym);
      WHILE sym = ORS.ident DO
        IdentList(ORB.Var, first); Type(tp);
        al := ORB.TypeAlign(tp);
        obj := first;
        WHILE obj # NIL DO
          obj.type := tp; obj.lev := level;
          varsize := ORB.AlignUp(varsize, al);
          obj.val := varsize; varsize := varsize + obj.type.size;
          IF obj.expo THEN obj.exno := exno; INC(exno) END ;
          obj := obj.next
        END ;
        Check(ORS.semicolon, "; missing")
      END
    END ;
    varsize := ORB.AlignUp(varsize, ORB.PtrSize);
    ptbase := pbsList;
    WHILE ptbase # NIL DO
      IF ptbase.type.base.form = ORB.Int THEN ORS.Mark("undefined pointer base") END ;
      ptbase := ptbase.next
    END ;
    IF (sym >= ORS.const) & (sym <= ORS.var) THEN ORS.Mark("declaration in bad order") END
  END Declarations;

  PROCEDURE ProcedureDecl;
    VAR proc: ORB.Object;
      type: ORB.Type;
      procid: ORS.Ident;
      x: ORG.Item;
      locblksize, parblksize: LONGINT;
      nestedId: INTEGER;
  BEGIN (* ProcedureDecl *) ORS.Get(sym);
    IF sym = ORS.times THEN ORS.Get(sym) END ;
    IF sym = ORS.ident THEN
      ORS.CopyId(procid); ORS.Get(sym);
      ORB.NewObj(proc, procid, ORB.Const);
      parblksize := 0;
      NEW(type); type.form := ORB.Proc; type.size := ORB.PtrSize; type.align := ORB.PtrSize;
      type.mno := 0;
      proc.type := type; proc.lev := level;
      IF level > 0 THEN nestedId := ORG.NextNestedId(); proc.val := nestedId
      ELSE nestedId := 0; proc.val := 0
      END ;
      CheckExport(proc.expo);
      IF proc.expo THEN proc.exno := exno; INC(exno) END ;
      ORB.OpenScope; INC(level); ORG.SetCurLev(level); type.base := ORB.noType;
      ProcedureType(type, parblksize);
      Check(ORS.semicolon, "no ;");
      locblksize := parblksize;
      Declarations(locblksize);
      proc.type.dsc := ORB.topScope.next;
      WHILE sym = ORS.procedure DO ProcedureDecl; Check(ORS.semicolon, "no ;") END ;
      ORG.EnterProc(proc, locblksize, nestedId);
      IF sym = ORS.begin THEN ORS.Get(sym); StatSequence END ;
      IF sym = ORS.return THEN
        ORS.Get(sym); expression(x);
        IF type.base = ORB.noType THEN ORS.Mark("this is not a function")
        ELSIF (type.base.form = ORB.Char) & (x.type.form = ORB.String) & (x.b = 2) & ~x.isHex THEN
          ORG.StrToChar(x)
        ELSIF ~CompTypes(type.base, x.type, FALSE) &
              ~((type.base.form = ORB.Int) & (x.type.form = ORB.Int)) THEN
          ORS.Mark("wrong result type")
        END
      ELSIF type.base.form # ORB.NoTyp THEN
        ORS.Mark("function without result"); type.base := ORB.noType
      END ;
      ORG.Return(type.base, x);
      ORB.CloseScope; DEC(level); ORG.SetCurLev(level);
      Check(ORS.end, "no END");
      IF sym = ORS.ident THEN
        IF ORS.id # procid THEN ORS.Mark("no match") END ;
        ORS.Get(sym)
      ELSE ORS.Mark("no proc id")
      END
    END
  END ProcedureDecl;

  PROCEDURE CompileFile*(inPath, outPath: ARRAY OF CHAR;
                         emitMain, writeSym, symOnly: BOOLEAN): BOOLEAN;
    VAR key: LONGINT;
      impid, impid1: ORS.Ident;
      T: Texts.Text;
      ok: BOOLEAN;
  BEGIN
    NEW(T); Texts.Open(T, inPath);
    IF T.len <= 0 THEN
      Texts.WriteString(W, "oberon-pir: cannot open ");
      Texts.WriteString(W, inPath); Texts.WriteLn(W);
      Texts.Append(Oberon.Log, W.buf);
      ok := FALSE
    ELSE
      ORS.Init(T, 0); ORS.Get(sym);
      IF sym = ORS.module THEN
        ORS.Get(sym);
        IF sym = ORS.times THEN ORS.Get(sym) END ;
        ORB.Init; ORB.OpenScope;
        IF sym = ORS.ident THEN ORS.CopyId(modid); ORS.Get(sym)
        ELSE ORS.Mark("identifier expected"); modid := "Main"
        END ;
        Check(ORS.semicolon, "no ;");
        level := 0; ORG.SetCurLev(0); dc := 0; exno := 1; key := 0;
        IF sym = ORS.import THEN
          ORS.Get(sym);
          WHILE sym = ORS.ident DO
            ORS.CopyId(impid); ORS.Get(sym);
            IF sym = ORS.becomes THEN
              ORS.Get(sym);
              IF sym = ORS.ident THEN ORS.CopyId(impid1); ORS.Get(sym)
              ELSE ORS.Mark("id expected"); impid1 := impid
              END
            ELSE impid1 := impid
            END ;
            ORB.Import(impid, impid1);
            IF sym = ORS.comma THEN ORS.Get(sym)
            ELSIF sym = ORS.ident THEN ORS.Mark("comma missing")
            END
          END ;
          Check(ORS.semicolon, "no ;")
        END ;
        ORG.Open(modid);
        Declarations(dc);
        WHILE sym = ORS.procedure DO ProcedureDecl; Check(ORS.semicolon, "no ;") END ;
        ORG.Header;
        IF sym = ORS.begin THEN ORS.Get(sym); StatSequence END ;
        Check(ORS.end, "no END");
        IF sym = ORS.ident THEN
          IF ORS.id # modid THEN ORS.Mark("no match") END ;
          ORS.Get(sym)
        ELSE ORS.Mark("identifier missing")
        END ;
        IF sym # ORS.period THEN ORS.Mark("period missing") END ;
        IF (ORS.errcnt = 0) & writeSym THEN
          newSF := TRUE;
          ORB.Export(modid, newSF, key)
        END ;
        IF (ORS.errcnt = 0) & (~symOnly) THEN
          ORG.Close(outPath, dc, emitMain)
        END ;
        ORB.CloseScope; pbsList := NIL
      ELSE ORS.Mark("must start with MODULE")
      END ;
      Texts.Close(T);
      ok := ORS.errcnt = 0
    END ;
    RETURN ok
  END CompileFile;

BEGIN
  Texts.OpenWriter(W);
  NEW(dummy); dummy.class := ORB.Var; dummy.type := ORB.intType;
  expression := expression0; Type := Type0; FormalType := FormalType0
END ORP.
