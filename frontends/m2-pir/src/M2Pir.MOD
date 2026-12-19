MODULE M2Pir; (* NW 6.3.83; WH 30.9.87; HS 17.9.91 / 29.5.92 *)
              (* PIR v1.0.0 Modula-2 Compiler (PIM4), 2026    *)

  (* Implementation according to Programming in Modula-2, Fourth Edition. *)

  FROM Terminal IMPORT WriteErrString, WriteErrLn;
  FROM FileSystem IMPORT File, Response, Close, Delete;
  FROM FileUtil IMPORT ClearSearchPaths, AddSearchPath, SetOutDir,
                       MakeOutPath, ExtLookup;
  FROM Args IMPORT ArgCount, GetArg;
  FROM M2DA IMPORT
       WordSize, MinInt, MaxInt, PtrSize, Standard, rngchk, ovflchk, TypeAlign,
       inttyp, cardtyp, realtyp, chartyp, bitstyp, dbltyp, notyp,
       stringtyp, lrltyp, undftyp, addrtyp, mainmod, sysmod,
       ObjPtr, StrPtr, ParPtr, ConstValue, StrForm, ObjClass;
  FROM M2SA IMPORT
       Symbol, sym, id, numtyp, intval, dblval, realval, lrlval, source, IdBuf,
       scanerr, errCount, curLine, curCol, InitScanner, GetSym, Diff, KeepId, Mark;
  FROM M2TA IMPORT
       topScope, Scope, NewObj, NewStr, NewPar, NewImp,
       NewScope, CloseScope, Find, FindImport, FindInScope, CheckUDP,
       MarkHeap, ReleaseHeap, InitTableHandler;
  FROM M2RA IMPORT
       ModNo, ModList, RefFile,
       InitRef, InRef, OpenRef, OutUnit, CloseRef;
  FROM M2EA IMPORT
       GlbVarStartAdr, LocVarStartAdr, wlev,
       AllocVar, AllocPar, AllocFld,
       GenItem, GenIndex, GenField, GenDeRef, GenNeg, GenNot, GenAnd,
       GenOr, GenSingSet, GenSet, GenIn, GenOp, GenWith, GenWith2,
       GenStParam, GenStFct, InitM2EM;
  FROM M2CA IMPORT
       LabelRange, curPrio, GenAssign, GenFJ, GenCFJ, GenBJ, GenCBJ,
       FixLink, PlaceLabel, PrepCall, GenParam, GenCall,
       GenResult, GenReturn,
       GenCase1, GenCase2, GenCase3,
       GenFor1, GenFor2, GenFor3, GenFor4,
       GenLoop1, GenExit, GenLoop2,
       GenInitMainMod, InitM2CM;
  FROM M2HA IMPORT
       ItemMode, Item, curLev,
       LongVal, WordVal, SetConInt, ConvertTyp, GenHalt,
       PushForBound, PopForBound,
       EmitProcPrologue, EmitReturn, InitM2HM;
  FROM M2LA IMPORT
       SetTarget, SetPtrSize, SetPtrAlign, SetDebugInfo, SetSourceFile, EmitLoc,
       InitM2LM, NewLabel, AllocString, AllocPrivGlobal,
       BeginFunc, BeginInitFunc, EmitLabelDef, EndFunc,
       RecordLocalInit, OutPirFile;
  IMPORT M2RT;

  CONST NL = 255;
        NofCases = 128;
        MaxProcLocInits = 64;
        EnumTypSize = 1;
        SetTypSize = WordSize DIV 8;

  TYPE Str256 = ARRAY [0..NL] OF CHAR;

  VAR pno: INTEGER;
      mno: INTEGER;
      locModCnt: INTEGER;
      procLocInitObj: ARRAY [0..MaxProcLocInits-1] OF ObjPtr;
      nProcLocInits: INTEGER;
      isdef, isimp, ok: BOOLEAN;
      inFile, outFile: Str256;
      hasOutFile: BOOLEAN;

  PROCEDURE Type(VAR typ: StrPtr); FORWARD;
  PROCEDURE Expression(VAR x: Item); FORWARD;
  PROCEDURE Block(ancestor: ObjPtr; qual: BOOLEAN;
                  VAR adr: INTEGER); FORWARD;

  PROCEDURE err(n: INTEGER);
  BEGIN Mark(n)
  END err;

  PROCEDURE CheckSym(s: Symbol; n: INTEGER);
  BEGIN
    IF sym = s THEN GetSym ELSE Mark(n) END
  END CheckSym;

  PROCEDURE qualident(VAR obj: ObjPtr);
  BEGIN
    obj := Find(id); GetSym;
    WHILE (sym = period) & (obj # NIL) & (obj^.class = Module) DO
      GetSym;
      IF sym = ident THEN
        obj := FindInScope(id, obj^.root); GetSym;
        IF (obj # NIL) & NOT obj^.exported THEN obj := NIL END
      ELSE err(10)
      END
    END
  END qualident;

  PROCEDURE ConstExpression(VAR x: Item);
  BEGIN Expression(x);
    IF x.mode # conMd THEN
      err(44);
      SetConInt(x, 1D, undftyp);
    END
  END ConstExpression;

  PROCEDURE CheckComp(t0, t1: StrPtr);
  BEGIN
    IF t0^.form = Range THEN t0 := t0^.RBaseTyp END;
    IF t1^.form = Range THEN t1 := t1^.RBaseTyp END;
    IF t0 # t1 THEN err(61) END;
  END CheckComp;

  PROCEDURE CaseLabelList(Ltyp: StrPtr; VAR n: INTEGER;
                          VAR tab: ARRAY OF LabelRange; armLbl: INTEGER);
    VAR x, y: Item; i: INTEGER; f: StrForm;
        xt, yt: StrPtr;
        lx, ly: LONGINT;
  BEGIN
    WHILE Ltyp^.form = Range DO Ltyp := Ltyp^.RBaseTyp END;
    f := Ltyp^.form;
    IF (f < Bool) OR ((f > Enum) & (f # Double)) THEN err(83) END;
    LOOP ConstExpression(x);
      xt := x.typ;
      WHILE xt^.form = Range DO xt := xt^.RBaseTyp END;
      IF (Ltyp # dbltyp) OR (xt # inttyp) THEN CheckComp(Ltyp, xt) END;
      IF sym = ellipsis THEN
        GetSym; ConstExpression(y);
        yt := y.typ;
        WHILE yt^.form = Range DO yt := yt^.RBaseTyp END;
        IF (Ltyp # dbltyp) OR (yt # inttyp) THEN CheckComp(Ltyp, yt) END;
        IF LongVal(x) > LongVal(y) THEN err(63); y := x END;
      ELSE y := x
      END;
      lx := LongVal(x); ly := LongVal(y);
      IF Ltyp = inttyp THEN
        IF (lx < LONG(MinInt)) OR (lx > LONG(MaxInt)) OR
           (ly < LONG(MinInt)) OR (ly > LONG(MaxInt)) THEN
          err(138)
        END
      END;
      i := n;
      IF i < NofCases THEN
        LOOP
          IF i = 0 THEN EXIT END;
          IF tab[i - 1].low <= ly THEN
            IF tab[i - 1].high >= lx THEN err(62) END;
            EXIT
          END;
          tab[i] := tab[i - 1]; DEC(i)
        END;
        WITH tab[i] DO
          low := lx; high := ly; label := armLbl
        END;
        INC(n)
      ELSE err(92)
      END;
      IF sym = comma THEN GetSym
      ELSIF (sym = number) OR (sym = ident) THEN err(11)
      ELSE EXIT
      END
    END
  END CaseLabelList;

  PROCEDURE Subrange(VAR typ: StrPtr);
    VAR x, y: Item; f: StrForm;
  BEGIN typ := NewStr(Range); ConstExpression(x);
    WHILE x.typ^.form = Range DO x.typ := x.typ^.RBaseTyp END;
    f := x.typ^.form;
    IF (f >= Bool) & (f <= Enum) THEN typ^.min := WordVal(x) ELSE err(82) END;
    CheckSym(ellipsis, 21); ConstExpression(y);
    CheckComp(x.typ, y.typ);
    WITH typ^ DO
      max := WordVal(y);
      IF min > max THEN err(63); min := max END;
      RBaseTyp := x.typ; size := x.typ^.size;
    END
  END Subrange;

  PROCEDURE SimpleType(VAR typ: StrPtr);
    VAR obj, last: ObjPtr; typ0: StrPtr; n: INTEGER;
  BEGIN typ := undftyp;
    IF sym = ident THEN
      qualident(obj);
      IF (obj # NIL) & (obj^.class = Typ) THEN typ := obj^.typ
      ELSE err(52)
      END;
      IF sym = lbrak THEN
        WHILE typ^.form = Range DO typ := typ^.RBaseTyp END;
        GetSym; typ0 := typ; Subrange(typ);
        IF typ^.RBaseTyp # typ0 THEN
          IF (typ0 = inttyp) & (typ^.RBaseTyp = cardtyp) THEN
            typ^.RBaseTyp := inttyp
          ELSE err(61)
          END
        END;
        IF sym = rbrak THEN GetSym ELSE err(16);
          IF sym = rparen THEN GetSym END
        END
      END
    ELSIF sym = lparen THEN
      GetSym; typ := NewStr(Enum); last := NIL; n := 0;
      LOOP
        IF sym = ident THEN
          obj := NewObj(id, Const); KeepId;
          obj^.conval.Ch := CHR(n MOD 256);
          obj^.conval.I := n;
          obj^.conval.D := LONG(n);
          IF n > 255 THEN err(300) END;
          obj^.conval.prev := last; obj^.typ := typ;
          last := obj; INC(n); GetSym
        ELSE err(10)
        END;
        IF sym = comma THEN GetSym
        ELSIF sym = ident THEN err(11)
        ELSE EXIT
        END
      END;
      WITH typ^ DO
        ConstLink := last; NofConst := n; size := EnumTypSize
      END;
      CheckSym(rparen, 15)
    ELSIF sym = lbrak THEN
      GetSym; Subrange(typ);
      IF sym = rbrak THEN GetSym ELSE err(16);
        IF sym = rparen THEN GetSym END
      END
    ELSE err(32)
    END
  END SimpleType;

  PROCEDURE FieldListSequence(VAR maxadr: INTEGER; adr: INTEGER);
    VAR fld1, last, tagfldtyp: ObjPtr; typ: StrPtr;

    PROCEDURE VariantPart;
      VAR lastadr, N: INTEGER;
          tab: ARRAY [0..NofCases-1] OF LabelRange;
    BEGIN maxadr := adr; N := 0;
      LOOP
        IF sym < bar THEN
          CaseLabelList(typ, N, tab, 0);
          CheckSym(colon, 13); FieldListSequence(lastadr, adr);
          IF lastadr > maxadr THEN maxadr := lastadr END
        END;
        IF sym = bar THEN GetSym ELSE EXIT END
      END;
      IF sym = else THEN
        GetSym; FieldListSequence(lastadr, adr);
        IF lastadr > maxadr THEN maxadr := lastadr END
      END
    END VariantPart;

  BEGIN typ := undftyp;
    IF (sym = ident) OR (sym = case) THEN
      LOOP
        IF sym = ident THEN last := topScope^.last;
          LOOP
            IF sym = ident THEN
              fld1 := NewObj(id, Field); KeepId; GetSym
            ELSE err(10)
            END;
            IF sym = comma THEN GetSym
            ELSIF sym = ident THEN err(11)
            ELSE EXIT
            END
          END;
          CheckSym(colon, 13); Type(typ);
          fld1 := last^.next;
          WHILE fld1 # NIL DO
            fld1^.typ := typ; AllocFld(fld1, adr); fld1 := fld1^.next
          END
        ELSIF sym = case THEN
          GetSym; fld1 := NIL; tagfldtyp := NIL;
          IF sym = ident THEN
            fld1 := NewObj(id, Field); KeepId; GetSym
          END;
          CheckSym(colon, 13);
          IF sym = ident THEN qualident(tagfldtyp) ELSE err(10) END;
          IF (tagfldtyp # NIL) & (tagfldtyp^.class = Typ) THEN
            typ := tagfldtyp^.typ
          ELSE err(52)
          END;
          IF fld1 # NIL THEN fld1^.typ := typ; AllocFld(fld1, adr) END;
          CheckSym(of, 23); VariantPart; adr := maxadr;
          CheckSym(end, 20)
        END;
        IF sym = semicolon THEN GetSym
        ELSIF sym = ident THEN err(12)
        ELSE EXIT
        END
      END
    END;
    maxadr := adr
  END FieldListSequence;

  PROCEDURE FormalType(VAR typ: StrPtr);
    VAR objtyp: ObjPtr;
  BEGIN typ := undftyp;
    IF sym = array THEN
      GetSym; typ := NewStr(Array);
      WITH typ^ DO
        strobj := NIL; size := PtrSize + 4; dyn := TRUE
      END;
      CheckSym(of, 23);
      IF sym = ident THEN
        qualident(objtyp);
        IF (objtyp # NIL) & (objtyp^.class = Typ) THEN
          typ^.ElemTyp := objtyp^.typ
        ELSE err(52)
        END
      ELSE err(10)
      END
    ELSIF sym = ident THEN
      qualident(objtyp);
      IF (objtyp # NIL) & (objtyp^.class = Typ) THEN
        typ := objtyp^.typ
      ELSE typ := undftyp; err(52)
      END
    ELSE err(10)
    END
  END FormalType;

  PROCEDURE FormalTypeList(ptyp: StrPtr);
    VAR obj: ObjPtr; par, par0, par1: ParPtr; isvar: BOOLEAN;
  BEGIN par := NIL;
    IF (sym = ident) OR (sym = var) OR (sym = array) THEN
      LOOP
        IF sym = var THEN GetSym; isvar := TRUE ELSE isvar := FALSE END;
        par := NewPar(0, isvar, par); FormalType(par^.typ);
        IF sym = comma THEN GetSym
        ELSIF sym = ident THEN err(11)
        ELSE EXIT
        END
      END
    END;
    CheckSym(rparen, 15);
    par1 := NIL; (* reverse list *)
    WHILE par # NIL DO
      par0 := par; par := par0^.next; par0^.next := par1; par1 := par0
    END;
    ptyp^.firstPar := par1;
    IF sym = colon THEN
      GetSym; ptyp^.resTyp := undftyp;
      IF sym = ident THEN qualident(obj);
        IF (obj # NIL) & (obj^.class = Typ) THEN
          IF (obj^.typ^.form = Array) OR (obj^.typ^.form = Record) THEN
            err(81)
          ELSE
            ptyp^.resTyp := obj^.typ
          END
        ELSE err(52)
        END
      ELSE err(10)
      END
    ELSE ptyp^.resTyp := notyp
    END
  END FormalTypeList;

  PROCEDURE ArrayType(VAR typ: StrPtr);
    VAR a, b: INTEGER;
        it: StrPtr;
  BEGIN typ := NewStr(Array); typ^.dyn := FALSE; a := 0; b := 0;
    SimpleType(typ^.IndexTyp);
    it := typ^.IndexTyp;
    IF it^.form = Range THEN
      a := it^.min; b := it^.max;
    ELSIF it^.form = Enum THEN
      a := 0; b := it^.NofConst - 1;
    ELSIF it^.form = Char THEN
      a := 0; b := 255;
    ELSIF it^.form = Bool THEN
      a := 0; b := 1;
    ELSE
      err(94); it^.form := Range; it^.RBaseTyp := inttyp; it^.min := 0; it^.max := 0;
    END;
    IF sym = of THEN
      GetSym; Type(typ^.ElemTyp)
    ELSIF sym = comma THEN
      GetSym; ArrayType(typ^.ElemTyp)
    ELSE err(23)
    END;
    IF b >= 0 THEN
      IF b - MaxInt >= a THEN err(210); a := b END
    ELSIF a < 0 THEN
      IF b >= a + MaxInt THEN err(210); a := b END
    END;
    a := b - a + 1; b := typ^.ElemTyp^.size;
    IF (b = 0) OR (MaxInt DIV b >= a) THEN a := a * b ELSE err(210); a := 4 END;
    typ^.size := a;
  END ArrayType;

  PROCEDURE Type(VAR typ: StrPtr);
    VAR obj: ObjPtr; btyp: StrPtr;
        al: INTEGER;
  BEGIN
    IF sym < lparen THEN err(33);
      REPEAT GetSym UNTIL sym >= lparen
    END;
    IF sym = array THEN
      GetSym; ArrayType(typ)
    ELSIF sym = record THEN
      GetSym; typ := NewStr(Record); NewScope(Typ);
      FieldListSequence(typ^.size, 0); typ^.firstFld := topScope^.next;
      al := TypeAlign(typ);
      IF al > 1 THEN
        typ^.size := ((typ^.size + al - 1) DIV al) * al;
      END;
      CheckSym(end, 20); CloseScope
    ELSIF sym = set THEN
      GetSym; CheckSym(of, 23);
      typ := NewStr(Set); SimpleType(typ^.SBaseTyp);
      btyp := typ^.SBaseTyp;
      IF btyp^.form = Enum THEN
        IF btyp^.NofConst > WordSize THEN err(209) END
      ELSIF btyp^.form = Range THEN
        IF (btyp^.min < 0) OR (btyp^.max >= WordSize) THEN err(209) END
      ELSE err(60)
      END;
      typ^.size := SetTypSize
    ELSIF sym = pointer THEN
      GetSym; typ := NewStr(Pointer);
      typ^.BaseId := 0; typ^.size := PtrSize; CheckSym(to, 24);
      IF sym = ident THEN qualident(obj);
        IF obj = NIL THEN typ^.BaseId := id; KeepId (* forward ref *)
        ELSIF obj^.class = Typ THEN typ^.PBaseTyp := obj^.typ
        ELSE err(52)
        END
      ELSE Type(typ^.PBaseTyp)
      END
    ELSIF sym = procedure THEN
      GetSym; typ := NewStr(ProcTyp); typ^.size := PtrSize;
      IF sym = lparen THEN
        GetSym; FormalTypeList(typ)
      ELSE typ^.resTyp := notyp;
      END
    ELSE
      SimpleType(typ)
    END;
    IF (sym < semicolon) OR (else < sym) THEN err(34);
      WHILE (sym < ident) OR ((else < sym) & (sym < begin)) DO
        GetSym
      END
    END
  END Type;

  PROCEDURE selector(VAR x: Item; obj: ObjPtr);
    VAR y: Item;
  BEGIN GenItem(x, obj, Scope);
    LOOP
      IF sym = lbrak THEN GetSym;
        LOOP Expression(y); GenIndex(x, y);
          IF sym = comma THEN GetSym ELSE EXIT END
        END;
        CheckSym(rbrak, 16)
      ELSIF sym = period THEN
        GetSym;
        IF sym = ident THEN
          IF (x.typ # NIL) & (x.typ^.form = Record) THEN
            obj := FindInScope(id, x.typ^.firstFld); GenField(x, obj)
          ELSE err(57)
          END;
          GetSym
        ELSE err(10)
        END
      ELSIF sym = arrow THEN
        GetSym; GenDeRef(x)
      ELSE EXIT
      END
    END
  END selector;

  PROCEDURE ActualParameters(fpar: ParPtr; callId: INTEGER);
    VAR apar: Item;
  BEGIN
    IF sym # rparen THEN
      LOOP Expression(apar);
        IF fpar # NIL THEN
          GenParam(apar, fpar, callId); fpar := fpar^.next
        ELSE err(64)
        END;
        IF sym = comma THEN GetSym
        ELSIF (lparen <= sym) & (sym <= ident) THEN err(11); GetSym
        ELSE EXIT
        END
      END
    END;
    IF fpar # NIL THEN err(65) END
  END ActualParameters;

  PROCEDURE StandProcCall(VAR p: Item);
    VAR x: Item; m: Standard; n: INTEGER;
  BEGIN m := p.proc^.std; n := 0;
    IF (m = Halt) & (sym # lparen) THEN
      GenHalt(0);
      p.typ := notyp;
    ELSE
      CheckSym(lparen, 22);
      IF sym # rparen THEN
        LOOP Expression(x);
          GenStParam(p, x, m, n, sym = comma); INC(n);
          IF sym = comma THEN GetSym ELSIF sym # ident THEN EXIT END
        END;
      END;
      CheckSym(rparen, 15); GenStFct(m, n)
    END
  END StandProcCall;

  PROCEDURE Element(VAR x: Item);
    VAR e1, e2: Item;
  BEGIN Expression(e1);
    IF sym = ellipsis THEN
      GetSym; Expression(e2);
      GenSet(x, e1, e2)
    ELSE GenSingSet(x, e1)
    END;
  END Element;

  PROCEDURE Sets(VAR x: Item; styp: StrPtr);
    VAR y: Item;
  BEGIN x.typ := styp; y.typ := styp;
    IF sym # rbrace THEN
      Element(x);
      LOOP
        IF sym = comma THEN GetSym
        ELSIF (lparen <= sym) & (sym <= ident) THEN err(11)
        ELSE EXIT
        END;
        y.typ := styp;
        Element(y); GenOp(plus, x, y)
      END
    ELSE SetConInt(x, 0D, styp);
    END;
    CheckSym(rbrace, 17)
  END Sets;

  PROCEDURE Factor(VAR x: Item);
    VAR obj: ObjPtr; xt: StrPtr; fpar: ParPtr; callId: INTEGER;
  BEGIN
    IF sym < lparen THEN err(31);
      REPEAT GetSym UNTIL sym >= lparen
    END;
    IF sym = ident THEN
      qualident(obj);
      IF sym = lbrace THEN
        GetSym;
        IF (obj # NIL) & (obj^.class = Typ) & (obj^.typ^.form = Set) THEN
          Sets(x, obj^.typ)
        ELSE err(52); Sets(x, bitstyp)
        END
      ELSE
        selector(x, obj);
        IF (x.mode = codMd) & (x.proc^.std # NonStand) THEN StandProcCall(x)
        ELSIF sym = lparen THEN GetSym;
          IF x.mode = typMd THEN
            xt := x.typ; Expression(x);
            ConvertTyp(xt, x); x.typ := xt;
          ELSE
            PrepCall(x, fpar, callId);
            ActualParameters(fpar, callId);
            GenCall(x, callId);
          END;
          CheckSym(rparen, 15)
        END
      END
    ELSIF sym = number THEN
      GetSym;
      CASE numtyp OF
        1: SetConInt(x, LONG(intval), inttyp)
      | 2: SetConInt(x, dblval, dbltyp)
      | 3: SetConInt(x, LONG(intval MOD 256), chartyp)
      | 4: SetConInt(x, 0D, realtyp); x.val.R := realval
      | 5: SetConInt(x, 0D, lrltyp); x.val.X := lrlval
      END
    ELSIF sym = string THEN
      SetConInt(x, 0D, stringtyp);
      AllocString(id, x.val.D0, x.val.D1); x.val.D2 := 0; GetSym
    ELSIF sym = lparen THEN
      GetSym; Expression(x); CheckSym(rparen, 15)
    ELSIF sym = lbrace THEN GetSym; Sets(x, bitstyp)
    ELSIF sym = not THEN
      GetSym; Factor(x); GenNot(x)
    ELSE err(31); SetConInt(x, 0D, undftyp)
    END
  END Factor;

  PROCEDURE Term(VAR x: Item);
    VAR y: Item; mulop: Symbol;
  BEGIN Factor(x);
    WHILE (times <= sym) & (sym <= and) DO
      mulop := sym; GetSym;
      IF mulop = and THEN GenAnd(x) END;
      Factor(y); GenOp(mulop, x, y)
    END
  END Term;

  PROCEDURE SimpleExpression(VAR x: Item);
    VAR y: Item; addop: Symbol;
  BEGIN
    IF sym = minus THEN
      GetSym; Term(x); GenNeg(x)
    ELSE
      IF sym = plus THEN GetSym END;
      Term(x)
    END;
    WHILE (plus <= sym) & (sym <= or) DO
      addop := sym; GetSym;
      IF addop = or THEN GenOr(x) END;
      Term(y); GenOp(addop, x, y)
    END
  END SimpleExpression;

  PROCEDURE Expression(VAR x: Item);
    VAR y: Item; relation: Symbol;
  BEGIN SimpleExpression(x);
    IF (eql <= sym) & (sym <= in) THEN
      relation := sym; GetSym;
      SimpleExpression(y);
      IF relation = in THEN GenIn(x, y)
      ELSE GenOp(relation, x, y) END;
    END
  END Expression;

  PROCEDURE Priority;
    VAR x: Item;
  BEGIN
    IF sym = lbrak THEN
      GetSym; ConstExpression(x);
      IF (x.typ = inttyp) & (x.val.I < 16) THEN curPrio := x.val.I
      ELSE err(147)
      END;
      CheckSym(rbrak, 16)
    ELSE curPrio := 0
    END
  END Priority;

  PROCEDURE ImportList(impmod: ObjPtr);
    VAR obj: ObjPtr;
  BEGIN
    IF (impmod # NIL) & (impmod^.class # Module) THEN
      err(55); impmod := NIL
    END;
    LOOP
      IF sym = ident THEN
        IF impmod = NIL THEN obj := FindImport(id)
        ELSE obj := FindInScope(id, impmod^.root);
          IF (obj # NIL) & NOT obj^.exported THEN obj := NIL END
        END;
        IF obj # NIL THEN NewImp(topScope, obj) ELSE err(50) END;
        GetSym
      ELSE err(10)
      END;
      IF sym = comma THEN GetSym
      ELSIF sym = ident THEN err(11)
      ELSE EXIT
      END
    END;
    CheckSym(semicolon, 12)
  END ImportList;

  PROCEDURE ExportList;
    VAR obj, eobj, lob: ObjPtr;
  BEGIN
    LOOP
      IF sym = ident THEN
        obj := FindInScope(id, topScope^.right);
        IF (obj # NIL) & (obj^.class # Temp) THEN
          obj^.exported := TRUE;
          IF (obj^.class = Typ) & (obj^.typ^.form = Enum) THEN
            eobj := obj^.typ^.ConstLink;
            WHILE eobj # NIL DO
              lob := FindInScope(eobj^.name, topScope^.right);
              IF lob # NIL THEN lob^.exported := TRUE END;
              eobj := eobj^.conval.prev
            END
          END
        ELSE
          obj := NewObj(id, Temp); KeepId
        END;
        GetSym
      ELSE err(10)
      END;
      IF sym = comma THEN GetSym
      ELSIF sym = ident THEN err(11)
      ELSE EXIT
      END
    END;
    CheckSym(semicolon, 12)
  END ExportList;

  PROCEDURE Block(ancestor: ObjPtr; qual: BOOLEAN; VAR adr: INTEGER);
    VAR obj, last, eobj, locProc: ObjPtr; newtypdef, hasChildren: BOOLEAN;
        id0: INTEGER; x, initItem: Item; typ: StrPtr;
        curExitLbl: INTEGER;
        myLocIdx, baseLocInit, k, initCid, gsz, gid: INTEGER;
        dummyFp: ParPtr;

    PROCEDURE ChangeAllRefs(opaS, newS: StrPtr);
      VAR mod: ObjPtr;

      PROCEDURE ChangeTyp(VAR t: StrPtr); FORWARD;

      PROCEDURE ChangeParams(first: ParPtr);
        VAR par: ParPtr;
      BEGIN par := first;
        WHILE par # NIL DO ChangeTyp(par^.typ); par := par^.next END;
      END ChangeParams;

      PROCEDURE ChangeFields(first: ObjPtr);
        VAR ob: ObjPtr;
      BEGIN ob := first;
        WHILE ob # NIL DO ChangeTyp(ob^.typ); ob := ob^.next END;
      END ChangeFields;

      PROCEDURE ChangeTyp(VAR t: StrPtr);
        VAR this: StrPtr;
      BEGIN this := t;
        IF this # NIL THEN
          WITH this^ DO
            CASE form OF
              Pointer: IF PBaseTyp = opaS THEN PBaseTyp := newS END
            | ProcTyp: ChangeParams(firstPar); ChangeTyp(resTyp)
            | Opaque:  IF this = opaS THEN t := newS END
            | Array:   ChangeTyp(ElemTyp)
            | Record:  ChangeFields(firstFld)
            ELSE
            END;
          END;
        END;
      END ChangeTyp;

      PROCEDURE ChangeObjects(root: ObjPtr);
        VAR ob: ObjPtr;
      BEGIN ob := root;
        WHILE ob # NIL DO
          WITH ob^ DO
            CASE class OF
              Const, Typ, Var, Field: ChangeTyp(typ)
            | Proc: ChangeParams(firstParam); ChangeTyp(typ)
            | Code: ChangeParams(firstArg); ChangeTyp(typ)
            ELSE
            END;
          END;
          ob := ob^.next;
        END;
      END ChangeObjects;

    BEGIN
      mod := ModList^.next;
      WHILE mod # NIL DO ChangeObjects(mod^.firstObj); mod := mod^.next END;
      IF ancestor # mainmod THEN err(101) END;
    END ChangeAllRefs;

    PROCEDURE FormalParameters(proc: ObjPtr);
      VAR isvar: BOOLEAN; size: INTEGER;
          par, par0, par1: ParPtr; typ0: StrPtr;
    BEGIN par := NIL; size := 0;
      IF (sym = ident) OR (sym = var) THEN
        LOOP par1 := par; isvar := FALSE;
          IF sym = var THEN GetSym; isvar := TRUE END;
          LOOP
            IF sym = ident THEN
              par := NewPar(id, isvar, par); KeepId; GetSym
            ELSE err(10)
            END;
            IF sym = comma THEN GetSym
            ELSIF sym = ident THEN err(11)
            ELSIF sym = var THEN err(11); GetSym
            ELSE EXIT
            END
          END;
          CheckSym(colon, 13); FormalType(typ0); par0 := par;
          WHILE par0 # par1 DO
            par0^.typ := typ0; AllocPar(par0, size); par0 := par0^.next;
          END;
          IF sym = semicolon THEN GetSym
          ELSIF sym = ident THEN err(12)
          ELSE EXIT
          END
        END
      END;
      par1 := NIL; (* reverse list *)
      WHILE par # NIL DO
        par0 := par; par := par0^.next; par0^.next := par1; par1 := par0
      END;
      proc^.firstParam := par1; proc^.pd^.size := size;
      CheckSym(rparen, 15)
    END FormalParameters;

    PROCEDURE CheckParameters(proc: ObjPtr);
      VAR isvar: BOOLEAN;
          par, par0, par1: ParPtr; typ0: StrPtr;
    BEGIN par0 := proc^.firstParam;
      IF (sym = ident) OR (sym = var) THEN
        LOOP par1 := par0; isvar := FALSE;
          IF sym = var THEN GetSym; isvar := TRUE END;
          LOOP
            IF sym = ident THEN
              IF par0 # NIL THEN par0^.name := id; par0 := par0^.next
              ELSE err(66)
              END;
              KeepId; GetSym
            ELSE err(10)
            END;
            IF sym = comma THEN GetSym
            ELSIF sym = ident THEN err(11)
            ELSIF sym = var THEN err(11); GetSym
            ELSE EXIT
            END
          END;
          CheckSym(colon, 13); FormalType(typ0); par := par1;
          WHILE par # par0 DO
            IF (par^.typ # typ0) &
               ((par^.typ^.form # Array) OR (typ0^.form # Array) OR
                NOT par^.typ^.dyn OR NOT typ0^.dyn OR
                (par^.typ^.ElemTyp # typ0^.ElemTyp)) THEN err(69)
            END;
            IF par^.varpar # isvar THEN err(68) END;
            par := par^.next
          END;
          IF sym = semicolon THEN GetSym
          ELSIF sym = ident THEN err(12)
          ELSE EXIT
          END
        END
      END;
      IF par0 # NIL THEN err(70) END;
      CheckSym(rparen, 15)
    END CheckParameters;

    PROCEDURE MakeParameterObjects(proc: ObjPtr; VAR fadr: INTEGER);
      VAR par: ParPtr; ob: ObjPtr;
          al, sz: INTEGER;
    BEGIN par := proc^.firstParam;
      WHILE par # NIL DO
        ob := NewObj(par^.name, Var);
        ob^.typ := par^.typ;
        ob^.vmod := 0;
        ob^.vlev := curLev;
        ob^.varpar := par^.varpar;
        IF (par^.typ^.form = Array) & par^.typ^.dyn THEN
          al := TypeAlign(addrtyp); sz := PtrSize + 4;
        ELSIF par^.varpar THEN
          al := TypeAlign(addrtyp); sz := PtrSize;
        ELSE
          al := TypeAlign(par^.typ);
          sz := par^.typ^.size;
          IF sz < 1 THEN sz := 1 END;
        END;
        IF al > 1 THEN fadr := ((fadr + al - 1) DIV al) * al END;
        ob^.vadr := fadr;
        fadr := fadr + sz;
        par := par^.next;
      END
    END MakeParameterObjects;

    PROCEDURE ProcedureDeclaration(VAR proc: ObjPtr);
      VAR padr: INTEGER; res: ObjPtr;
    BEGIN
      proc := FindInScope(id, topScope^.right);
      IF (proc # NIL) & (proc^.class = Proc) & (proc^.pmod = 0) &
         (((proc^.pd^.adr = 0) & (ancestor = mainmod) & (curLev = 0) & isimp) OR
          (proc^.pd^.forward & (proc^.pd^.lev = curLev))) THEN
        IF proc^.pd^.adr = 0 THEN proc^.pd^.exp := TRUE END;
        CheckSym(ident, 10);
        IF sym = lparen THEN
          GetSym; CheckParameters(proc);
          IF sym = colon THEN GetSym;
            IF sym = ident THEN qualident(res);
              IF (res = NIL) OR (res^.class # Typ) OR (res^.typ # proc^.typ) THEN
                err(71)
              END
            ELSE err(10)
            END
          ELSIF proc^.typ # notyp THEN err(72)
          END
        ELSE
          IF proc^.firstParam # NIL THEN err(73) END;
          IF proc^.typ # notyp THEN err(72) END;
        END
      ELSE (* new procedure *)
        proc := NewObj(id, Proc); KeepId;
        WITH proc^ DO
          pmod := 0; typ := notyp; firstParam := NIL;
        END;
        WITH proc^.pd^ DO
          forward := FALSE; exp := FALSE;
          inLocalMod := (ancestor # mainmod);
          lev := curLev; adr := 0; size := 0; INC(pno); num := pno;
        END;
        CheckSym(ident, 10);
        IF sym = lparen THEN
          GetSym; FormalParameters(proc);
          IF sym = colon THEN
            GetSym; proc^.typ := undftyp;
            IF sym = ident THEN qualident(res);
              IF (res # NIL) & (res^.class = Typ) THEN
                IF (res^.typ^.form = Array) OR (res^.typ^.form = Record) THEN
                  err(81)
                ELSE
                  proc^.typ := res^.typ
                END
              ELSE err(52)
              END
            ELSE err(10)
            END
          END
        END
      END;
      CheckSym(semicolon, 12);
      IF NOT isdef THEN
        MarkHeap; NewScope(Proc); INC(curLev);
        IF sym = forward THEN GetSym;
          WITH proc^.pd^ DO
            IF exp OR forward THEN err(74) END;
            forward := TRUE; exp := FALSE;
            lev := curLev - 1; adr := 1;
          END;
        ELSE
          padr := LocVarStartAdr();
          MakeParameterObjects(proc, padr);
          proc^.pd^.adr := 1;
          proc^.pd^.forward := FALSE;
          Block(proc, FALSE, padr);
        END;
        DEC(curLev); CloseScope; ReleaseHeap; CheckSym(semicolon, 12);
      END
    END ProcedureDeclaration;

    PROCEDURE ModuleDeclaration(VAR mod: ObjPtr; VAR madr: INTEGER);
      VAR prio, mid: INTEGER; mqual: BOOLEAN; impmod: ObjPtr;
    BEGIN mqual := FALSE;
      IF sym = ident THEN mid := id; KeepId; GetSym
      ELSE err(10); mid := 0
      END;
      mod := NewObj(mid, Module);
      INC(mno); mod^.modno := mno; prio := curPrio; Priority;
      CheckSym(semicolon, 12); NewScope(Module);
      WHILE (sym = from) OR (sym = import) DO impmod := NIL;
        IF sym = from THEN GetSym;
          IF sym = ident THEN
            impmod := FindImport(id); GetSym
          ELSE err(10)
          END;
          CheckSym(import, 30)
        ELSE GetSym
        END;
        ImportList(impmod)
      END;
      IF sym = export THEN GetSym;
        IF sym = qualified THEN GetSym; mqual := TRUE END;
        ExportList
      END;
      Block(mod, mqual, madr);
      CloseScope; curPrio := prio
    END ModuleDeclaration;

    PROCEDURE StatSeq;
      VAR sobj: ObjPtr; fpar: ParPtr; sx, sy: Item;
          L0, L1, loopL, savedExit, callId: INTEGER;

      PROCEDURE CasePart;
        VAR cx: Item; n: INTEGER;
            dispLbl, elseLbl, endLbl, armLbl: INTEGER;
            caseReg: LONGINT;
            isSigned: BOOLEAN;
            tab: ARRAY [0..NofCases-1] OF LabelRange;
      BEGIN n := 0; endLbl := 0;
        Expression(cx); GenCase1(cx, dispLbl, caseReg, isSigned); CheckSym(of, 23);
        LOOP
          IF sym < bar THEN
            armLbl := NewLabel();
            CaseLabelList(cx.typ, n, tab, armLbl);
            CheckSym(colon, 13);
            EmitLabelDef(armLbl);
            StatSeq;
            GenCase2(endLbl);
          END;
          IF sym = bar THEN GetSym ELSE EXIT END
        END;
        elseLbl := NewLabel();
        EmitLabelDef(elseLbl);
        IF sym = else THEN
          GetSym; StatSeq; GenCase2(endLbl);
        ELSE
          GenHalt(1);
        END;
        GenCase3(caseReg, dispLbl, elseLbl, endLbl, n, isSigned, tab);
      END CasePart;

      PROCEDURE ForPart;
        VAR fobj: ObjPtr;
            v, e1, e2, e3: Item;
            limSlot, fL0, fL1: INTEGER;
            startConst, limConst, fstep: LONGINT;
            isConstStart, isConstLim, hasBound: BOOLEAN;
      BEGIN fobj := NIL;
        IF sym = ident THEN
          fobj := Find(id);
          IF fobj # NIL THEN
            IF (fobj^.class # Var) OR fobj^.varpar OR (fobj^.vmod > 0) THEN err(75) END
          ELSE err(50)
          END;
          GetSym
        ELSE err(10)
        END;
        GenItem(v, fobj, Scope);
        IF sym = becomes THEN GetSym ELSE err(19);
          IF sym = eql THEN GetSym END
        END;
        Expression(e1);
        isConstStart := (e1.mode = conMd);
        IF isConstStart THEN startConst := LongVal(e1) ELSE startConst := 0D END;
        GenFor1(v, e1);
        CheckSym(to, 24); Expression(e2);
        GenFor2(v, e1, e2, limSlot, limConst, isConstLim);
        IF sym = by THEN
          GetSym; ConstExpression(e3)
        ELSE SetConInt(e3, 1D, inttyp);
        END;
        GenFor3(v, e3, limSlot, limConst, isConstLim, fL0, fL1);
        hasBound := FALSE;
        IF (fobj # NIL) & isConstStart & isConstLim & (e3.mode = conMd) THEN
          fstep := LongVal(e3);
          IF (fstep > 0D) & (startConst <= limConst) THEN
            PushForBound(fobj, startConst, limConst);
            hasBound := TRUE;
          ELSIF (fstep < 0D) & (startConst >= limConst) THEN
            PushForBound(fobj, limConst, startConst);
            hasBound := TRUE;
          END;
        END;
        CheckSym(do, 25); StatSeq;
        IF hasBound THEN PopForBound END;
        GenFor4(v, e3, limSlot, limConst, isConstLim, fL0, fL1);
      END ForPart;

    BEGIN
      LOOP
        IF sym < ident THEN err(35);
          REPEAT GetSym UNTIL sym >= ident
        END;
        IF (sym = ident) OR ((if <= sym) & (sym <= for)) THEN
          EmitLoc(curLine, curCol);
        END;
        IF sym = ident THEN
          qualident(sobj); selector(sx, sobj);
          IF sym = becomes THEN
            GetSym; Expression(sy); GenAssign(sx, sy)
          ELSIF sym = eql THEN
            err(19); GetSym; Expression(sy); GenAssign(sx, sy)
          ELSIF (sx.mode = codMd) & (sx.proc^.std # NonStand) THEN
            StandProcCall(sx);
            IF sx.typ # notyp THEN err(76) END
          ELSE
            PrepCall(sx, fpar, callId);
            IF sym = lparen THEN
              GetSym; ActualParameters(fpar, callId); CheckSym(rparen, 15)
            ELSIF fpar # NIL THEN err(65)
            END;
            GenCall(sx, callId);
            IF sx.typ # notyp THEN err(76) END
          END
        ELSIF sym = if THEN
          GetSym; Expression(sx); GenCFJ(sx, L0);
          CheckSym(then, 27); StatSeq; L1 := 0;
          WHILE sym = elsif DO
            GetSym; GenFJ(L1); FixLink(L0); Expression(sx);
            GenCFJ(sx, L0); CheckSym(then, 27); StatSeq
          END;
          IF sym = else THEN
            GetSym; GenFJ(L1); FixLink(L0); StatSeq
          ELSE FixLink(L0)
          END;
          FixLink(L1); CheckSym(end, 20)
        ELSIF sym = case THEN
          GetSym; CasePart; CheckSym(end, 20)
        ELSIF sym = while THEN
          GetSym; L1 := 0; PlaceLabel(L1); Expression(sx); GenCFJ(sx, L0);
          CheckSym(do, 25); StatSeq; GenBJ(L1); FixLink(L0);
          CheckSym(end, 20)
        ELSIF sym = repeat THEN
          GetSym; L0 := 0; PlaceLabel(L0); StatSeq;
          IF sym = until THEN
            GetSym; Expression(sx); GenCBJ(sx, L0)
          ELSE err(26)
          END
        ELSIF sym = loop THEN
          GetSym;
          savedExit := curExitLbl;
          GenLoop1(loopL, curExitLbl);
          StatSeq; CheckSym(end, 20);
          GenLoop2(loopL, curExitLbl);
          curExitLbl := savedExit;
        ELSIF sym = for THEN
          GetSym; ForPart; CheckSym(end, 20)
        ELSIF sym = with THEN
          GetSym; sx.typ := NIL;
          IF sym = ident THEN
            qualident(sobj); selector(sx, sobj);
            IF (sx.mode = varMd) & (sx.typ^.form = Record) THEN
              NewScope(Typ); GenWith(sx, adr); topScope^.name := wlev;
              topScope^.right := sx.typ^.firstFld;
            ELSE err(57); sx.typ := NIL
            END
          ELSE err(10)
          END;
          CheckSym(do, 25); StatSeq; CheckSym(end, 20);
          IF sx.typ # NIL THEN CloseScope; GenWith2 END;
        ELSIF sym = exit THEN
          GetSym;
          IF curExitLbl >= 0 THEN GenExit(curExitLbl) ELSE err(39) END;
        ELSIF sym = return THEN
          GetSym;
          IF sym < semicolon THEN
            Expression(sx);
            GenResult(sx, ancestor);
          ELSE
            IF (ancestor^.class = Proc) & (ancestor^.typ # notyp) THEN err(139) END;
            EmitReturn(FALSE, sx, notyp);
          END
        END;
        IF sym = semicolon THEN GetSym
        ELSIF (sym <= ident) OR ((if <= sym) & (sym <= for)) THEN err(12)
        ELSE EXIT
        END
      END
    END StatSeq;

    PROCEDURE CheckExports(ob: ObjPtr);
    BEGIN
      IF ob # NIL THEN
        IF ob^.class = Temp THEN Mark(80)
        ELSIF (NOT qual) & ob^.exported THEN
          NewImp(topScope^.left, ob)
        END;
        CheckExports(ob^.left); CheckExports(ob^.right)
      END
    END CheckExports;

    PROCEDURE CheckUDProc(ob: ObjPtr);
    BEGIN
      WHILE ob # NIL DO
        IF (ob^.class = Proc) & (ob^.pmod = 0) &
           ((ob^.pd^.adr = 0) OR ob^.pd^.forward) THEN err(89)
        END;
        ob := ob^.next
      END
    END CheckUDProc;

  BEGIN (* Block *)
    baseLocInit := nProcLocInits;
    hasChildren := FALSE;
    LOOP
      IF sym = const THEN
        GetSym;
        WHILE sym = ident DO
          id0 := id; KeepId; GetSym;
          IF sym = eql THEN GetSym; ConstExpression(x)
          ELSIF sym = becomes THEN err(18); GetSym; ConstExpression(x)
          ELSE err(18)
          END;
          obj := NewObj(id0, Const); obj^.typ := x.typ; obj^.conval := x.val;
          IF (x.typ = stringtyp) & (obj^.conval.D2 = 0) THEN
            obj^.conval.D2 := id; KeepId
          END;
          CheckSym(semicolon, 12)
        END
      ELSIF sym = type THEN
        GetSym;
        WHILE sym = ident DO
          typ := undftyp; obj := NIL; newtypdef := TRUE;
          IF isimp & (ancestor = mainmod) & (curLev = 0) THEN
            obj := FindInScope(id, topScope^.right);
            IF (obj # NIL) & (obj^.class = Typ) & (obj^.typ^.form = Opaque) &
               (obj^.mod = mainmod) THEN
              newtypdef := FALSE
            END
          END;
          IF newtypdef THEN id0 := id; KeepId END;
          GetSym;
          IF sym = eql THEN GetSym; Type(typ)
          ELSIF (sym = becomes) OR (sym = colon) THEN err(18); GetSym; Type(typ)
          ELSIF NOT isdef THEN err(18)
          ELSE typ := NewStr(Opaque); typ^.size := PtrSize
          END;
          IF newtypdef THEN
            obj := NewObj(id0, Typ); obj^.typ := typ; obj^.mod := mainmod;
            IF typ^.strobj = NIL THEN typ^.strobj := obj END;
            IF qual & obj^.exported & (typ^.form = Enum) THEN
              eobj := typ^.ConstLink;
              WHILE eobj # NIL DO
                eobj^.exported := TRUE;
                eobj := eobj^.conval.prev
              END
            END;
          ELSIF (typ^.form = Pointer) OR (typ^.form = Addr) OR (typ^.form = ProcTyp) THEN
            ChangeAllRefs(obj^.typ, typ)
          ELSE err(101)
          END;
          CheckUDP(obj, topScope^.right);
          CheckSym(semicolon, 12)
        END
      ELSIF sym = var THEN
        GetSym;
        WHILE sym = ident DO last := topScope^.last; obj := last;
          LOOP
            IF sym = ident THEN
              obj := NewObj(id, Var); KeepId; GetSym
            ELSE err(10)
            END;
            IF sym = comma THEN GetSym
            ELSIF sym = ident THEN err(11)
            ELSE EXIT
            END
          END;
          CheckSym(colon, 13); Type(typ);
          WHILE (last # obj) & (last # NIL) DO
            last := last^.next;
            IF last = NIL THEN last := obj END;
            last^.typ := typ;
            WITH last^ DO
              varpar := FALSE; vmod := 0; vlev := curLev;
            END;
            IF (NOT isdef) & (curLev = 0) THEN
              gsz := last^.typ^.size;
              IF gsz < 1 THEN gsz := 1 END;
              gid := AllocPrivGlobal(gsz, TypeAlign(last^.typ));
              IF gid > 0 THEN
                last^.vadr := -gid
              ELSE
                AllocVar(last, adr)
              END
            ELSE
              AllocVar(last, adr)
            END;
          END;
          CheckSym(semicolon, 12)
        END
      ELSIF sym = procedure THEN
        hasChildren := TRUE;
        GetSym; ProcedureDeclaration(obj)
      ELSIF sym = module THEN
        hasChildren := TRUE;
        GetSym; ModuleDeclaration(obj, adr); CheckSym(semicolon, 12)
      ELSE
        IF (sym # begin) & (sym # end) THEN err(36);
          REPEAT GetSym UNTIL (sym >= begin) OR (sym = end)
        END;
        IF (sym <= begin) OR (sym = eof) THEN EXIT END
      END
    END;

    curExitLbl := -1;
    myLocIdx := -1;
    locProc := NIL;
    IF ancestor^.class = Module THEN
      CheckExports(topScope^.right);
      ancestor^.firstObj := topScope^.next; ancestor^.root := topScope^.right
    ELSE
      ancestor^.firstLocal := topScope^.next;
    END;
    IF NOT isdef THEN CheckUDProc(topScope^.next) END;

    (* Open PIR function for this procedure or module init body *)
    IF NOT isdef THEN
      IF ancestor^.class = Proc THEN
        BeginFunc(mainmod, ancestor, ancestor^.pd^.exp, ancestor^.pd^.lev > 0);
        EmitProcPrologue(ancestor, adr, NOT hasChildren);
        FOR k := baseLocInit TO nProcLocInits - 1 DO
          SetConInt(initItem, 0D, notyp);
          initItem.mode := procMd;
          initItem.proc := procLocInitObj[k];
          PrepCall(initItem, dummyFp, initCid);
          GenCall(initItem, initCid);
        END;
        nProcLocInits := baseLocInit;
      ELSIF ancestor = mainmod THEN
        GenInitMainMod(ModList);
      ELSIF sym = begin THEN
        IF curLev = 0 THEN
          myLocIdx := locModCnt;
          INC(locModCnt);
          BeginInitFunc(mainmod, myLocIdx);
          RecordLocalInit(myLocIdx);
        ELSE
          NewScope(Proc);
          locProc := NewObj(ancestor^.name, Proc);
          locProc^.pmod := 0;
          locProc^.typ := notyp;
          locProc^.firstParam := NIL;
          WITH locProc^.pd^ DO
            forward := FALSE; exp := FALSE; inLocalMod := TRUE;
            lev := curLev; adr := 1; size := 0; INC(pno); num := pno;
          END;
          CloseScope;
          BeginFunc(mainmod, locProc, FALSE, TRUE);
          INC(curLev);
        END;
      END;
    END;

    IF sym = begin THEN
      IF isdef THEN err(37) END;
      GetSym; StatSeq;
    END;

    IF NOT isdef THEN
      IF ancestor^.class = Proc THEN
        GenReturn(ancestor);
      ELSIF ancestor = mainmod THEN
        EndFunc(FALSE, notyp);
      ELSIF myLocIdx >= 0 THEN
        EndFunc(FALSE, notyp);
      ELSIF locProc # NIL THEN
        EndFunc(FALSE, notyp);
        DEC(curLev);
        IF nProcLocInits < MaxProcLocInits THEN
          procLocInitObj[nProcLocInits] := locProc;
          INC(nProcLocInits);
        ELSE
          err(226);
        END;
      END;
    END;

    CheckSym(end, 20);
    IF isdef & (NOT scanerr) THEN OutUnit(ancestor) END;
    IF sym = ident THEN
      IF Diff(id, ancestor^.name) # 0 THEN err(77) END;
      GetSym
    ELSE err(10)
    END
  END Block;

  PROCEDURE CompilationUnit;
    VAR id0, adr: INTEGER;
        hdr, importMod: ObjPtr; impok, fOk: BOOLEAN;
        FName, TName: Str256;

    PROCEDURE GetFileName(j: INTEGER; VAR outN: ARRAY OF CHAR; ext: ARRAY OF CHAR);
      VAR i, L, ehi: INTEGER;
    BEGIN i := 0; L := ORD(IdBuf[j]) + j - 1;
      WHILE j < L DO INC(j); outN[i] := IdBuf[j]; INC(i) END;
      j := 0; ehi := HIGH(ext);
      WHILE (j <= ehi) & (ext[j] # 0C) DO
        outN[i] := ext[j]; INC(i); INC(j)
      END;
      outN[i] := 0C
    END GetFileName;

    PROCEDURE ImportModule;
      VAR iadr, ipno: INTEGER;
    BEGIN
      IF sym = ident THEN
        IF Diff(id, sysmod^.name) = 0 THEN importMod := sysmod
        ELSE
          GetFileName(id, FName, ".SBM");
          InRef(FName, hdr, iadr, ipno);
          IF hdr # NIL THEN importMod := hdr^.right
          ELSE importMod := NIL;
            WriteErrString("m2-pir: symbol file not found: ");
            WriteErrString(FName); WriteErrLn;
            impok := FALSE;
            scanerr := TRUE
          END
        END;
        GetSym
      ELSE err(10); importMod := NIL
      END
    END ImportModule;

  BEGIN
    GetSym; isdef := FALSE; isimp := FALSE; impok := TRUE;
    locModCnt := 0;
    nProcLocInits := 0;
    IF sym = definition THEN isdef := TRUE; GetSym
    ELSIF sym = implementation THEN isimp := TRUE; GetSym
    END;
    IF sym = module THEN
      GetSym;
      IF sym = ident THEN
        id0 := id; KeepId; GetSym;
        IF NOT isdef THEN Priority END;
        CheckSym(semicolon, 12);
        mainmod^.name := id0; mno := 0;
        NewScope(Module);
        IF isimp THEN
          GetFileName(id0, FName, ".SBM");
          InRef(FName, hdr, adr, pno);
          IF hdr # NIL THEN
            importMod := hdr^.right;
            topScope^.right := importMod^.root;
            topScope^.next := hdr^.next; topScope^.last := hdr^.last
          ELSE importMod := NIL;
            WriteErrString("m2-pir: own definition .SBM not found: ");
            WriteErrString(FName); WriteErrLn;
            impok := FALSE;
            scanerr := TRUE
          END
        ELSE
          adr := GlbVarStartAdr(); pno := 0;
          mainmod^.key^.k0 := 1; mainmod^.key^.k1 := 0; mainmod^.key^.k2 := 0;
        END;
        WHILE (sym = from) OR (sym = import) DO
          IF sym = from THEN
            GetSym; ImportModule; CheckSym(import, 30);
            ImportList(importMod)
          ELSE
            GetSym;
            LOOP ImportModule;
              IF importMod # NIL THEN NewImp(topScope, importMod) END;
              IF sym = comma THEN GetSym
              ELSIF sym # ident THEN EXIT
              END
            END;
            CheckSym(semicolon, 12)
          END
        END;
        IF sym = export THEN
          GetSym; err(38);
          WHILE (sym # semicolon) & (sym # eof) DO GetSym END;
          IF sym = semicolon THEN GetSym END
        END;
        IF impok THEN
          IF isdef THEN
            IF hasOutFile THEN
              TName := outFile;
            ELSE
              GetFileName(id0, FName, ".SBM");
              MakeOutPath(FName, TName);
            END;
            ExtLookup(RefFile, TName, TRUE, fOk);
            IF NOT fOk THEN
              WriteErrString("m2-pir: cannot open .SBM output: ");
              WriteErrString(TName); WriteErrLn;
              scanerr := TRUE;
            ELSE
              OpenRef;
            END;
          END;
          Block(mainmod, TRUE, adr);
          IF sym # period THEN err(14) END;
          IF NOT scanerr THEN
            IF isdef THEN
              CloseRef(adr, pno); Close(RefFile);
              IF RefFile.res # done THEN err(223) END;
            ELSE
              IF hasOutFile THEN
                TName := outFile;
              ELSE
                GetFileName(id0, FName, ".pir");
                MakeOutPath(FName, TName);
              END;
              OutPirFile(TName, adr, isimp, ModList);
            END;
          ELSE
            IF isdef THEN Delete(RefFile) END;
          END
        END;
        CloseScope; ReleaseHeap
      ELSE err(10)
      END
    ELSE err(28)
    END
  END CompilationUnit;

  (* ---- CLI argument parsing ---- *)

  PROCEDURE StrEq(a, b: ARRAY OF CHAR): BOOLEAN;
    VAR i, ha, hb: INTEGER;
  BEGIN
    ha := HIGH(a); hb := HIGH(b);
    i := 0;
    LOOP
      IF (i > ha) OR (a[i] = 0C) THEN RETURN (i > hb) OR (b[i] = 0C) END;
      IF (i > hb) OR (b[i] = 0C) THEN RETURN FALSE END;
      IF a[i] # b[i] THEN RETURN FALSE END;
      INC(i);
    END;
  END StrEq;

  PROCEDURE HasPrefix(s, pref: ARRAY OF CHAR): BOOLEAN;
    VAR i, hs, hp: INTEGER;
  BEGIN
    hs := HIGH(s); hp := HIGH(pref);
    i := 0;
    WHILE (i <= hp) & (pref[i] # 0C) DO
      IF (i > hs) OR (s[i] # pref[i]) THEN RETURN FALSE END;
      INC(i);
    END;
    RETURN TRUE
  END HasPrefix;

  PROCEDURE SubStr(src: ARRAY OF CHAR; start: INTEGER; VAR dst: ARRAY OF CHAR);
    VAR i, j, hs, hd: INTEGER;
  BEGIN
    hs := HIGH(src); hd := HIGH(dst);
    i := start; j := 0;
    WHILE (i <= hs) & (j < hd) & (src[i] # 0C) DO
      dst[j] := src[i]; INC(i); INC(j);
    END;
    dst[j] := 0C;
  END SubStr;

  PROCEDURE ParseCLI(): BOOLEAN;
    VAR argc, i, n: INTEGER;
        arg, val: Str256;
  BEGIN
    ClearSearchPaths;
    rngchk := TRUE;
    ovflchk := FALSE;
    inFile[0] := 0C;
    outFile[0] := 0C;
    hasOutFile := FALSE;

    argc := ArgCount();
    i := 1;
    WHILE i < argc DO
      n := GetArg(i, arg);
      IF StrEq(arg, "-o") THEN
        INC(i);
        IF i >= argc THEN
          WriteErrString("m2-pir: missing argument for -o"); WriteErrLn;
          RETURN FALSE
        END;
        n := GetArg(i, outFile);
        hasOutFile := TRUE;
      ELSIF StrEq(arg, "-I") THEN
        INC(i);
        IF i >= argc THEN
          WriteErrString("m2-pir: missing argument for -I"); WriteErrLn;
          RETURN FALSE
        END;
        n := GetArg(i, val);
        AddSearchPath(val);
      ELSIF HasPrefix(arg, "-I") & (arg[2] # 0C) THEN
        SubStr(arg, 2, val);
        AddSearchPath(val);
      ELSIF StrEq(arg, "--out-dir") THEN
        INC(i);
        IF i >= argc THEN
          WriteErrString("m2-pir: missing argument for --out-dir"); WriteErrLn;
          RETURN FALSE
        END;
        n := GetArg(i, val);
        SetOutDir(val);
      ELSIF HasPrefix(arg, "--out-dir=") THEN
        SubStr(arg, 10, val);
        IF val[0] = 0C THEN
          WriteErrString("m2-pir: empty value for --out-dir="); WriteErrLn;
          RETURN FALSE
        END;
        SetOutDir(val);
      ELSIF HasPrefix(arg, "--target=") THEN
        SubStr(arg, 9, val);
        IF val[0] = 0C THEN
          WriteErrString("m2-pir: empty value for --target="); WriteErrLn;
          RETURN FALSE
        END;
        SetTarget(val);
      ELSIF StrEq(arg, "--target") THEN
        INC(i);
        IF i >= argc THEN
          WriteErrString("m2-pir: missing argument for --target"); WriteErrLn;
          RETURN FALSE
        END;
        n := GetArg(i, val);
        IF val[0] = 0C THEN
          WriteErrString("m2-pir: empty value for --target"); WriteErrLn;
          RETURN FALSE
        END;
        SetTarget(val);
      ELSIF HasPrefix(arg, "--ptr-size=") THEN
        SubStr(arg, 11, val);
        IF StrEq(val, "2") THEN SetPtrSize(2)
        ELSIF StrEq(val, "4") THEN SetPtrSize(4)
        ELSIF StrEq(val, "8") THEN SetPtrSize(8)
        ELSE
          WriteErrString("m2-pir: invalid value for --ptr-size= (expected 2, 4, or 8): ");
          WriteErrString(val); WriteErrLn;
          RETURN FALSE
        END;
      ELSIF StrEq(arg, "--ptr-size") THEN
        INC(i);
        IF i >= argc THEN
          WriteErrString("m2-pir: missing argument for --ptr-size"); WriteErrLn;
          RETURN FALSE
        END;
        n := GetArg(i, val);
        IF StrEq(val, "2") THEN SetPtrSize(2)
        ELSIF StrEq(val, "4") THEN SetPtrSize(4)
        ELSIF StrEq(val, "8") THEN SetPtrSize(8)
        ELSE
          WriteErrString("m2-pir: invalid value for --ptr-size (expected 2, 4, or 8): ");
          WriteErrString(val); WriteErrLn;
          RETURN FALSE
        END;
      ELSIF HasPrefix(arg, "--ptr-align=") THEN
        SubStr(arg, 12, val);
        IF StrEq(val, "1") THEN SetPtrAlign(1)
        ELSIF StrEq(val, "2") THEN SetPtrAlign(2)
        ELSIF StrEq(val, "4") THEN SetPtrAlign(4)
        ELSIF StrEq(val, "8") THEN SetPtrAlign(8)
        ELSE
          WriteErrString("m2-pir: invalid value for --ptr-align= (expected 1, 2, 4, or 8): ");
          WriteErrString(val); WriteErrLn;
          RETURN FALSE
        END;
      ELSIF StrEq(arg, "--ptr-align") THEN
        INC(i);
        IF i >= argc THEN
          WriteErrString("m2-pir: missing argument for --ptr-align"); WriteErrLn;
          RETURN FALSE
        END;
        n := GetArg(i, val);
        IF StrEq(val, "1") THEN SetPtrAlign(1)
        ELSIF StrEq(val, "2") THEN SetPtrAlign(2)
        ELSIF StrEq(val, "4") THEN SetPtrAlign(4)
        ELSIF StrEq(val, "8") THEN SetPtrAlign(8)
        ELSE
          WriteErrString("m2-pir: invalid value for --ptr-align (expected 1, 2, 4, or 8): ");
          WriteErrString(val); WriteErrLn;
          RETURN FALSE
        END;
      ELSIF StrEq(arg, "--no-range-check") OR StrEq(arg, "-R") THEN
        rngchk := FALSE;
      ELSIF StrEq(arg, "--overflow-check") OR StrEq(arg, "-V") THEN
        ovflchk := TRUE;
      ELSIF StrEq(arg, "-g") THEN
        SetDebugInfo(TRUE);
      ELSIF StrEq(arg, "--emit-pir") THEN
        (* default behavior *)
      ELSIF StrEq(arg, "--help") OR StrEq(arg, "-h") THEN
        WriteErrString("Usage: m2-pir [--target=<triple>] [--ptr-size=<2|4|8>] [--ptr-align=<1|2|4|8>] [-I <dir>] [--out-dir <dir>] [-o <out>] [-g] [--no-range-check] <input.DEF|input.MOD>");
        WriteErrLn;
        M2RT.Halt(0);
      ELSIF arg[0] = "-" THEN
        WriteErrString("m2-pir: unknown option: ");
        WriteErrString(arg); WriteErrLn;
        RETURN FALSE
      ELSE
        IF inFile[0] # 0C THEN
          WriteErrString("m2-pir: multiple input files specified: ");
          WriteErrString(arg); WriteErrLn;
          RETURN FALSE
        END;
        SubStr(arg, 0, inFile);
      END;
      INC(i);
    END;
    IF inFile[0] = 0C THEN
      WriteErrString("m2-pir: no input file specified"); WriteErrLn;
      RETURN FALSE
    END;
    RETURN TRUE
  END ParseCLI;

BEGIN
  IF NOT ParseCLI() THEN
    M2RT.Halt(1);
  END;
  ExtLookup(source, inFile, FALSE, ok);
  IF NOT ok THEN
    WriteErrString("m2-pir: cannot open input file: ");
    WriteErrString(inFile); WriteErrLn;
    M2RT.Halt(1);
  END;
  sysmod^.key^.k0 := 0; sysmod^.key^.k1 := 0; sysmod^.key^.k2 := 0;
  InitScanner(inFile);
  SetSourceFile(inFile);
  InitTableHandler;
  InitRef;
  InitM2LM;
  InitM2HM;
  InitM2EM;
  InitM2CM;
  CompilationUnit;
  Close(source);
  IF scanerr THEN
    M2RT.Halt(1);
  END;
END M2Pir. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
