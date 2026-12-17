IMPLEMENTATION MODULE M2TA; (* NW 7.4.83; WH 10.1.86; HS 19.12.91 *)
                            (* PIR v1.0.0 refactoring, 2026       *)

  FROM M2DA IMPORT
       WordSize, NilVal, PtrSize, ObjPtr, Object, ObjClass, StrPtr, Structure,
       StrForm, Standard, ParPtr, Parameter, PDesc, PDPtr, KeyPtr, Key,
       mainmod, sysmod, MaxInt,
       undftyp, cardtyp, inttyp, booltyp, chartyp, bitstyp,
       realtyp, lrltyp, lwordtyp, dbltyp, proctyp, notyp, stringtyp,
       addrtyp, bytetyp, wordtyp, ALLOCATE, ResetHeap;
  FROM M2SA IMPORT
       id, Diff, Enter, Mark;

  VAR obj:      ObjPtr;
      universe: ObjPtr;
      BBtyp:    StrPtr;
      expo:     BOOLEAN;

  PROCEDURE FindInScope(id: INTEGER; root: ObjPtr): ObjPtr;
    VAR obj: ObjPtr; d: INTEGER;
  BEGIN obj := root;
    LOOP IF obj = NIL THEN EXIT END;
      d := Diff(id, obj^.name);
      IF d < 0 THEN obj := obj^.left
      ELSIF d > 0 THEN obj := obj^.right
      ELSE EXIT
      END
    END;
    RETURN obj
  END FindInScope;

  PROCEDURE Find(id: INTEGER): ObjPtr;
    VAR obj: ObjPtr;
  BEGIN Scope := topScope;
    LOOP obj := FindInScope(id, Scope^.right);
      IF obj # NIL THEN EXIT END;
      IF Scope^.kind = Module THEN
        obj := FindInScope(id, universe^.right); EXIT
      END;
      Scope := Scope^.left
    END;
    RETURN obj
  END Find;

  PROCEDURE FindImport(id: INTEGER): ObjPtr;
    VAR obj: ObjPtr;
  BEGIN Scope := topScope^.left;
    LOOP obj := FindInScope(id, Scope^.right);
      IF obj # NIL THEN EXIT END;
      IF Scope^.kind = Module THEN
        obj := FindInScope(id, universe^.right); EXIT
      END;
      Scope := Scope^.left
    END;
    RETURN obj
  END FindImport;

  PROCEDURE NewObj(id: INTEGER; cl: ObjClass): ObjPtr;
    VAR ob0, ob1: ObjPtr; d: INTEGER;
  BEGIN ob0 := topScope; ob1 := ob0^.right; d := 1;
    LOOP
      IF ob1 # NIL THEN
        d := Diff(id, ob1^.name);
        IF d < 0 THEN ob0 := ob1; ob1 := ob0^.left
        ELSIF d > 0 THEN ob0 := ob1; ob1 := ob0^.right
        ELSIF cl = Temp THEN
          IF ob1^.class = Temp THEN Mark(100)
          ELSE ob1^.exported := TRUE
          END;
          RETURN ob1
        ELSIF ob1^.class = Temp THEN (* export *)
          ob1^.exported := TRUE; ob1^.next := NIL;
          topScope^.last^.next := ob1; topScope^.last := ob1; EXIT
        ELSE (* double def: detached dummy preserves existing BST symbol *)
          Mark(100);
          ALLOCATE(ob1, SIZE(Object));
          ob1^.left := NIL; ob1^.right := NIL; ob1^.next := NIL;
          ob1^.exported := FALSE; EXIT
        END
      ELSE (* insert new object *) ALLOCATE(ob1, SIZE(Object));
        IF d < 0 THEN ob0^.left := ob1 ELSE ob0^.right := ob1 END;
        ob1^.left := NIL; ob1^.right := NIL; ob1^.next := NIL;
        IF cl # Temp THEN
          topScope^.last^.next := ob1; topScope^.last := ob1
        END;
        ob1^.exported := FALSE; EXIT
      END
    END;
    WITH ob1^ DO
      name := id; typ := undftyp; class := cl;
      CASE cl OF
      | Header: kind := Proc; last := NIL; heap := NIL; withadr := 0;
      | Const:  WITH conval DO
                  I := 0; D := 0D; R := 0.0; X := FLOATD(0);
                  B := FALSE; Ch := 0C; S := {}; prev := NIL;
                  D0 := 0; D1 := 0; D2 := 0; D3 := 0;
                END;
      | Typ:    mod := mainmod;
      | Var:    varpar := FALSE;
                vmod := 0; vlev := 0; vadr := 0;
      | Field:  offset := 0;
      | Proc:   ALLOCATE(pd, SIZE(PDesc)); firstParam := NIL; firstLocal := NIL;
                pmod := 0;
                pd^.forward := FALSE; pd^.exp := FALSE; pd^.inLocalMod := FALSE;
                pd^.num := 0; pd^.lev := 0; pd^.adr := 0; pd^.size := 0;
      | Code:   firstArg := NIL; std := Halt;
      | Module: key := NIL; firstObj := NIL; root := NIL; modno := 0;
                typ := notyp;
      | Temp:   baseref := 0;
      END;
    END;
    RETURN ob1
  END NewObj;

  PROCEDURE NewStr(frm: StrForm): StrPtr;
    VAR str: StrPtr;
  BEGIN ALLOCATE(str, SIZE(Structure));
    WITH str^ DO
      strobj := NIL; size := 0; ref := 0; form := frm;
      CASE frm OF
        Undef, Byte, Bool, Char, Int, Word, LWord, Double,
        Real, LongReal, Addr, Opaque, String: |
        Enum:    ConstLink := NIL; NofConst := 0 |
        Range:   RBaseTyp := undftyp; min := 0; max := 0 |
        Pointer: PBaseTyp := undftyp; BaseId := 0 |
        Set:     SBaseTyp := undftyp |
        Array:   ElemTyp := undftyp; IndexTyp := undftyp; dyn := FALSE |
        Record:  firstFld := NIL |
        ProcTyp: firstPar := NIL; resTyp := NIL
      END
    END;
    RETURN str
  END NewStr;

  PROCEDURE NewImp(scope, obj: ObjPtr);
    VAR ob0, ob1, ob1L, ob1R, ob1N: ObjPtr; d: INTEGER;
  BEGIN ob0 := scope; ob1 := ob0^.right; d := 1;
    LOOP
      IF ob1 # NIL THEN
        d := Diff(obj^.name, ob1^.name);
        IF d < 0 THEN ob0 := ob1; ob1 := ob1^.left
        ELSIF d > 0 THEN ob0 := ob1; ob1 := ob1^.right
        ELSIF ob1^.class = Temp THEN (* export *)
          ob1L := ob1^.left; ob1R := ob1^.right; ob1N := ob1^.next;
          ob1^ := obj^; ob1^.exported := TRUE;
          ob1^.left := ob1L; ob1^.right := ob1R; ob1^.next := ob1N; EXIT
        ELSE Mark(100); RETURN
        END
      ELSE (* insert copy of imported object *)
        ALLOCATE(ob1, SIZE(Object)); ob1^ := obj^;
        IF d < 0 THEN ob0^.left := ob1 ELSE ob0^.right := ob1 END;
        ob1^.left := NIL; ob1^.right := NIL; ob1^.next := NIL;
        ob1^.exported := FALSE; EXIT
      END
    END;
    IF (obj^.class = Typ) & (obj^.typ^.form = Enum) THEN
      ob0 := obj^.typ^.ConstLink;
      WHILE ob0 # NIL DO
        NewImp(scope, ob0);
        IF ob1^.exported THEN
          ob1N := FindInScope(ob0^.name, scope^.right);
          IF ob1N # NIL THEN ob1N^.exported := TRUE END
        END;
        ob0 := ob0^.conval.prev
      END
    END
  END NewImp;

  PROCEDURE NewPar(ident: INTEGER; isvar: BOOLEAN; last: ParPtr): ParPtr;
    VAR par: ParPtr;
  BEGIN ALLOCATE(par, SIZE(Parameter)); par^.name := ident;
    par^.varpar := isvar; par^.next := last; RETURN par
  END NewPar;

  PROCEDURE NewScope(cl: ObjClass);
    VAR hd: ObjPtr;
  BEGIN ALLOCATE(hd, SIZE(Object));
    WITH hd^ DO
      name := 0; typ := NIL; class := Header;
      left := topScope; right := NIL; last := hd; next := NIL; kind := cl
    END;
    topScope := hd
  END NewScope;

  PROCEDURE CloseScope;
  BEGIN topScope := topScope^.left
  END CloseScope;

  PROCEDURE FixStr(obj: ObjPtr; s: StrPtr);
    VAR fld: ObjPtr;
        par: ParPtr;
  BEGIN
    IF s = NIL THEN RETURN END;
    CASE s^.form OF
      Pointer:
        IF (s^.PBaseTyp = undftyp) & (s^.BaseId # 0) &
           (Diff(s^.BaseId, obj^.name) = 0) THEN
          s^.PBaseTyp := obj^.typ
        END
    | Record:
        fld := s^.firstFld;
        WHILE fld # NIL DO
          FixStr(obj, fld^.typ);
          fld := fld^.next
        END
    | Array:
        FixStr(obj, s^.ElemTyp)
    | ProcTyp:
        par := s^.firstPar;
        WHILE par # NIL DO
          FixStr(obj, par^.typ);
          par := par^.next
        END;
        FixStr(obj, s^.resTyp)
    ELSE
    END
  END FixStr;

  PROCEDURE CheckUDP(obj, node: ObjPtr);
    VAR par: ParPtr;
  BEGIN
    IF node # NIL THEN
      IF (node^.class = Typ) OR (node^.class = Var) THEN
        FixStr(obj, node^.typ)
      ELSIF node^.class = Proc THEN
        par := node^.firstParam;
        WHILE par # NIL DO
          FixStr(obj, par^.typ);
          par := par^.next
        END;
        FixStr(obj, node^.typ)
      END;
      CheckUDP(obj, node^.left); CheckUDP(obj, node^.right)
    END
  END CheckUDP;

  PROCEDURE MarkHeap;
  BEGIN ALLOCATE(topScope^.heap, 0); topScope^.name := id
  END MarkHeap;

  PROCEDURE ReleaseHeap;
  BEGIN ResetHeap(topScope^.heap); id := topScope^.name
  END ReleaseHeap;

  PROCEDURE InitTableHandler;
  BEGIN
    proctyp^.size := PtrSize;
    addrtyp^.size := PtrSize;
    topScope := universe; mainmod^.firstObj := NIL; ReleaseHeap
  END InitTableHandler;

  PROCEDURE EnterTyp(VAR str: StrPtr; name: ARRAY OF CHAR;
                     frm: StrForm; sz: INTEGER);
  BEGIN obj := NewObj(Enter(name), Typ); str := NewStr(frm);
    obj^.typ := str; str^.strobj := obj; str^.size := sz;
    obj^.exported := expo
  END EnterTyp;

  PROCEDURE EnterProc(name: ARRAY OF CHAR; num: Standard; res: StrPtr);
  BEGIN obj := NewObj(Enter(name), Code);
    obj^.typ := res; obj^.std := num; obj^.exported := expo
  END EnterProc;

BEGIN topScope := NIL; Scope := NIL;
  NewScope(Module); universe := topScope;
  undftyp := NewStr(Undef); undftyp^.size := 1;
  notyp := NewStr(Undef); notyp^.size := 0;
  stringtyp := NewStr(String); stringtyp^.size := 0;
  BBtyp := NewStr(Range);
  ALLOCATE(mainmod, SIZE(Object));
  WITH mainmod^ DO
    class := Module; modno := 0; typ := notyp; next := NIL; exported := FALSE;
    ALLOCATE(key, SIZE(Key))
  END;

  (* initialization of Universe *)
  expo := FALSE;
  EnterTyp(booltyp,  "BOOLEAN",  Bool,     1);
  EnterTyp(chartyp,  "CHAR",     Char,     1);
  EnterTyp(inttyp,   "INTEGER",  Int,      2);
  EnterTyp(cardtyp,  "CARDINAL", Range,    2);
  EnterTyp(bitstyp,  "BITSET",   Set,      WordSize DIV 8);
  EnterTyp(dbltyp,   "LONGINT",  Double,   4);
  EnterTyp(realtyp,  "REAL",     Real,     4);
  EnterTyp(lrltyp,   "LONGREAL", LongReal, 8);
  EnterTyp(proctyp,  "PROC",     ProcTyp,  PtrSize);

  (* initialization of module SYSTEM *)
  NewScope(Module);
  expo := TRUE;
  EnterTyp(bytetyp,  "BYTE",      Byte,  1);
  EnterTyp(wordtyp,  "WORD",      Word,  2);
  EnterTyp(lwordtyp, "LONGCARD",  LWord, 4);
  EnterTyp(addrtyp,  "ADDRESS",   Addr,  PtrSize);
  EnterProc('ADR',    Adr,    addrtyp);
  EnterProc('SIZE',   Size,   inttyp);
  EnterProc('TSIZE',  Tsize,  inttyp);
  EnterProc('ASH',    XAsh,   inttyp);
  EnterProc('LSH',    XLsh,   inttyp);
  EnterProc('MSK',    XMsk,   inttyp);
  EnterProc('ROT',    XRot,   inttyp);
  EnterProc('VAL',    Val,    inttyp);
  EnterProc('LONG',   Long,   dbltyp);
  EnterProc('SHORT',  Short,  inttyp);
  EnterProc('Sqrt',   Sqrt,   realtyp);
  EnterProc('Entier', Entier, dbltyp);
  EnterProc('Round',  Round,  dbltyp);

  ALLOCATE(sysmod, SIZE(Object));
  WITH sysmod^ DO
    name := Enter("SYSTEM"); class := Module; modno := 0; typ := notyp;
    exported := FALSE; left := NIL; right := NIL; next := NIL;
    firstObj := topScope^.right; root := topScope^.right;
    ALLOCATE(key, SIZE(Key))
  END;
  CloseScope;

  (* initialization of Universe continued *)
  expo := FALSE;

  obj := NewObj(Enter("FALSE"), Const);
  obj^.typ := booltyp; obj^.conval.B := FALSE;
  obj := NewObj(Enter("TRUE"), Const);
  obj^.typ := booltyp; obj^.conval.B := TRUE;
  obj := NewObj(Enter("NIL"), Const);
  obj^.typ := addrtyp; obj^.conval.D := NilVal;
  WITH cardtyp^ DO
    RBaseTyp := inttyp; min := 0; max := MaxInt; size := 2;
  END;
  bitstyp^.SBaseTyp := BBtyp;
  WITH BBtyp^ DO
    RBaseTyp := inttyp; min := 0; max := WordSize - 1; size := 2;
  END;
  proctyp^.firstPar := NIL; proctyp^.resTyp := notyp;

  EnterProc('ABS',    Abs,    inttyp);
  EnterProc('CAP',    Cap,    chartyp);
  EnterProc('CHR',    Chr,    chartyp);
  EnterProc('DEC',    Dec,    notyp);
  EnterProc('EXCL',   Excl,   notyp);
  EnterProc('FLOAT',  Float,  realtyp);
  EnterProc('FLOATD', FloatD, lrltyp);
  EnterProc('HALT',   Halt,   notyp);
  EnterProc('HIGH',   High,   inttyp);
  EnterProc('INC',    Inc,    notyp);
  EnterProc('INCL',   Incl,   notyp);
  EnterProc('LONG',   Long,   dbltyp);
  EnterProc('MAX',    Max,    inttyp);
  EnterProc('MIN',    Min,    inttyp);
  EnterProc('ODD',    Odd,    booltyp);
  EnterProc('ORD',    Ord,    inttyp);
  EnterProc('SHORT',  Short,  inttyp);
  EnterProc('SIZE',   Size,   inttyp);
  EnterProc('TRUNC',  Trunc,  inttyp);
  EnterProc('TRUNCD', TruncD, dbltyp);
  EnterProc('VAL',    Val,    inttyp);

  MarkHeap

END M2TA. (* Copyright Departement Informatik, ETH Zuerich, Switzerland, 1992 *)
